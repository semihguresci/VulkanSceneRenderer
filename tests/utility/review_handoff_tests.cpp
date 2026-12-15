#include "Container/utility/ReviewHandoff.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/BimCoordinationReport.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

class ReviewHandoff : public testing::Test {
protected:
  fs::path root, source, project, model, buffer, destination;
  ReviewProject document;

  void SetUp() override {
    root = fs::temp_directory_path() /
        ("review-collect-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(root));
    source = root / "source";
    project = source / "test.vsrproject";
    model = source / "models" / pathFromUtf8("café.gltf");
    buffer = source / "payload.bin";
    destination = root / "copy";
    fs::create_directories(model.parent_path());
    writeFileAtomically(model, R"({"asset":{"version":"2.0"},"buffers":[{"uri":"../payload.bin","byteLength":262144}]})");
    writeFileAtomically(buffer, std::string(262144, 'A'));
    document.sources.push_back({.key = "design", .path = model, .fingerprint = FingerprintFileContent(model),
        .gltfScene = 1u, .dependencies = {{"../payload.bin", FingerprintFileContent(buffer)}}});
    document.selection = ReviewProjectSelection{.sourceKey = "design",
        .fingerprint = ReviewProjectSourceRevision(document.sources.front()), .gltfSourceNode = 7, .gltfScene = 1};
    SaveReviewProject(project, document);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  void noPublication() const {
    EXPECT_FALSE(fs::exists(destination));
    for (const auto& entry : fs::directory_iterator(root))
      EXPECT_FALSE(pathToUtf8(entry.path().filename()).starts_with(".collecting-"));
  }
};

TEST_F(ReviewHandoff, StablePathsPreserveParentLinksAndRelocatedSelection) {
  const auto plan = PreviewReviewHandoff(project, true);
  ASSERT_TRUE(plan.ready);
  ASSERT_TRUE(plan.complete);
  ASSERT_EQ(plan.files.size(), 3u);
  EXPECT_EQ(plan, PreviewReviewHandoff(project, true));
  uint64_t progress{};
  const auto copy = CollectReviewHandoff(plan, destination, {}, [&](uint64_t current, uint64_t total) {
    EXPECT_FALSE(fs::exists(destination));
    EXPECT_EQ(total, plan.totalBytes);
    EXPECT_LE(progress, current);
    EXPECT_LE(current, total);
    progress = current;
  });
  EXPECT_EQ(progress, plan.totalBytes);
  EXPECT_EQ(copy, destination / "review.vsrproject");
  EXPECT_EQ(FingerprintFileContent(project), plan.projectFingerprint);
  fs::rename(source, root / "unavailable");
  const auto recipient = root / "another folder";
  fs::rename(destination, recipient);
  const auto check = VerifyReviewHandoff(recipient);
  EXPECT_TRUE(check.valid);
  EXPECT_TRUE(check.complete);
  EXPECT_EQ(check.totalBytes, plan.totalBytes);
  const auto loaded = LoadReviewProject(recipient / copy.filename());
  EXPECT_EQ(loaded.selection, document.selection);
  EXPECT_EQ(loaded.sources[0].dependencies, document.sources[0].dependencies);
  EXPECT_EQ(InspectReviewProjectSource(loaded.sources[0]).status, ReviewProjectSourceStatus::Identical);
  EXPECT_EQ(loaded.sources[0].path.filename(), model.filename());
  EXPECT_EQ(FingerprintFileContent(loaded.sources[0].path.parent_path() / "../payload.bin"),
            document.sources[0].dependencies[0].fingerprint);
}

TEST_F(ReviewHandoff, CoordinationEvidenceAndLinkedTopicTravelWithTheReview) {
  const auto ifc = source / "models" / "site.ifc";
  writeFileAtomically(ifc, "site model");
  document.sources.push_back({.key = "site", .kind = ReviewProjectSourceKind::BimModel, .path = ifc,
                              .fingerprint = FingerprintFileContent(ifc)});
  const auto revision = ReviewProjectSourceRevision(document.sources.back());
  const BimCoordinationOccurrence wall{"site", "#40", "wall"}, pipe{"site", "#60", "pipe"};
  auto& check = CreateBimCoordinationCheck(document.coordinationChecks, "Walls versus pipes",
      {.first = {.members = {wall}}, .second = {.members = {pipe}}});
  RecordBimCoordinationRun(check, {.sources = {{"site", revision, std::string(64, 'b')}},
      .first = {wall}, .second = {pipe}, .hits = {{{wall, pipe}, .001}}, .checkedPairs = 1});
  auto& row = check.findings.at(0);
  ReviewBimCoordinationFinding(row, BimCoordinationDisposition::InReview, "Check sleeve clearance");
  row.topicGuid = "4fa7020b-9aac-4382-93e1-ae8a3766d167";
  SaveReviewProject(project, document);
  const auto plan = PreviewReviewHandoff(project, true);
  ASSERT_TRUE(plan.ready);
  ASSERT_EQ(plan.projectVersion, 16u);
  const auto collected = CollectReviewHandoff(plan, destination);
  fs::rename(source, root / "unavailable");
  EXPECT_TRUE(VerifyReviewHandoff(destination).valid);
  const auto loaded = LoadReviewProject(collected);
  ASSERT_EQ(loaded.coordinationChecks, document.coordinationChecks);
  const auto report = Json::parse(ExportBimCoordinationJson(loaded.coordinationChecks.front()));
  EXPECT_EQ(report.at("check"), Json::parse(std::ifstream(collected)).at("coordinationChecks").at(0));
  EXPECT_EQ(report.at("counts").at("new"), 1);
  EXPECT_TRUE(report.at("complete").get<bool>());
}

TEST_F(ReviewHandoff, CancellationBeforeDuringAndAfterPayloadCopyLeavesNoDestination) {
  const auto plan = PreviewReviewHandoff(project, true);
  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_THROW((void)PreviewReviewHandoff(project, true, cancelled.get_token()), ModelImportCancelled);
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination, cancelled.get_token()), ModelImportCancelled);
  for (const bool finalChunk : {false, true}) {
    std::stop_source operation;
    const auto cancel = [&](uint64_t copied, uint64_t total) {
      if (finalChunk ? copied == total : copied >= 65536 && copied < total) operation.request_stop();
    };
    EXPECT_THROW((void)CollectReviewHandoff(plan, destination, operation.get_token(), cancel), ModelImportCancelled);
    EXPECT_TRUE(operation.stop_requested());
    noPublication();
  }
}

TEST_F(ReviewHandoff, ChangedAfterPreviewOrLateInCopyCannotPublish) {
  const auto plan = PreviewReviewHandoff(project, true);
  writeFileAtomically(buffer, std::string(262144, 'B'));
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination), std::runtime_error);
  noPublication();
  writeFileAtomically(buffer, std::string(262144, 'A'));
  const auto mutate = [&](uint64_t copied, uint64_t total) {
    if (copied == total) writeFileAtomically(buffer, std::string(262144, 'C'));
  };
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination, {}, mutate), std::runtime_error);
  noPublication();
  EXPECT_EQ(PreviewReviewHandoff(project, true).files.back().status, ReviewHandoffStatus::Changed);
}

TEST_F(ReviewHandoff, CopyFailureAndCompetingDestinationNeverReplaceAnything) {
  const auto plan = PreviewReviewHandoff(project, true);
  const auto fail = [](uint64_t copied, uint64_t) {
    if (copied) throw std::system_error(std::make_error_code(std::errc::no_space_on_device));
  };
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination, {}, fail), std::system_error);
  noPublication();
  const auto compete = [&](uint64_t copied, uint64_t total) {
    if (copied == total) {
      fs::create_directory(destination);
      writeFileAtomically(destination / "keep", "other writer");
    }
  };
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination, {}, compete), std::system_error);
  EXPECT_FALSE(fs::exists(destination / "handoff.json"));
  EXPECT_EQ(fs::file_size(destination / "keep"), 12u);
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination), std::invalid_argument);
}

TEST_F(ReviewHandoff, RechecksStagedBytesBeforePublishing) {
  const auto plan = PreviewReviewHandoff(project, true);
  bool changed = false;
  const auto corrupt = [&](uint64_t copied, uint64_t total) {
    if (copied != total) return;
    for (const auto& item : fs::directory_iterator(root)) {
      if (!pathToUtf8(item.path().filename()).starts_with(".collecting-")) continue;
      writeFileAtomically(item.path() / plan.files.back().destination, std::string(262144, 'Z'));
      changed = true;
    }
  };
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination, {}, corrupt), std::runtime_error);
  EXPECT_TRUE(changed);
  noPublication();
}

TEST_F(ReviewHandoff, RejectsEditedPreviewAndStaleOrUnresolvedReferences) {
  auto plan = PreviewReviewHandoff(project, true);
  plan.files.back().destination = "../outside.bin";
  EXPECT_THROW((void)CollectReviewHandoff(plan, destination), std::runtime_error);
  EXPECT_FALSE(fs::exists(root / "outside.bin"));
  document.selection->fingerprint = FingerprintFileContent(model);
  SaveReviewProject(project, document);
  EXPECT_THROW((void)PreviewReviewHandoff(project, true, {}, plan.projectFingerprint), std::runtime_error);
  const auto stale = PreviewReviewHandoff(project, true);
  EXPECT_FALSE(stale.ready);
  ASSERT_FALSE(stale.diagnostics.empty());
  EXPECT_NE(stale.diagnostics.front().find("selection"), std::string::npos);
  noPublication();
}

TEST_F(ReviewHandoff, RefusesAbsoluteDependenciesAndNonregularFiles) {
  document.selection.reset();
  document.sources.front().dependencies.front().path = buffer;
  SaveReviewProject(project, document);
  const auto absolute = PreviewReviewHandoff(project, true);
  EXPECT_FALSE(absolute.ready);
  EXPECT_EQ(absolute.files.back().status, ReviewHandoffStatus::Unsupported);
  document.sources.front().dependencies.front().path = "../payload.bin";
  SaveReviewProject(project, document);
  fs::rename(buffer, source / "moved.bin");
  fs::create_directory(buffer);
  const auto folder = PreviewReviewHandoff(project, true);
  EXPECT_FALSE(folder.ready);
  EXPECT_EQ(folder.files.back().status, ReviewHandoffStatus::Unreadable);
  noPublication();
}

TEST_F(ReviewHandoff, ReceiptCannotHideFilesForgeTotalsOrAuthorizeExternalProjectPaths) {
  const auto path = CollectReviewHandoff(PreviewReviewHandoff(project, true), destination);
  const auto receipt = destination / "handoff.json";
  const auto original = Json::parse(std::ifstream(receipt));
  auto forged = original;
  forged.at("files").erase(1);
  writeFileAtomically(receipt, forged.dump());
  EXPECT_FALSE(VerifyReviewHandoff(destination).valid);
  forged = original;
  forged["totalBytes"] = 0;
  writeFileAtomically(receipt, forged.dump());
  EXPECT_FALSE(VerifyReviewHandoff(destination).valid);
  writeFileAtomically(receipt, original.dump());
  EXPECT_TRUE(VerifyReviewHandoff(destination).valid);
  // Even an identical resource outside the copy is an invalid dependency.
  SaveReviewProject(path, document);
  const auto bad = VerifyReviewHandoff(destination);
  EXPECT_FALSE(bad.valid);
  EXPECT_FALSE(bad.complete);
  EXPECT_FALSE(bad.diagnostics.empty());
}

TEST_F(ReviewHandoff, UnsupportedAuthoredImagesAndCaseFoldedCollisionsBlockPreview) {
  const auto image = source / "plan.tga";
  writeFileAtomically(image, "unsupported");
  document.sceneObjects.assets.push_back({.id = "plan", .kind = ReviewSceneAssetKind::Image, .path = image,
      .fingerprint = FingerprintFileContent(image), .width = 1, .height = 1});
  document.sceneObjects.nodes.push_back({.id = 1, .name = "Plan", .kind = ReviewSceneNodeKind::Image,
      .asset = "plan", .dimensions = {1, 1}});
  SaveReviewProject(project, document);
  const auto unsupported = PreviewReviewHandoff(project, true);
  EXPECT_FALSE(unsupported.ready);
  EXPECT_EQ(unsupported.files.back().status, ReviewHandoffStatus::Unsupported);
  document.sceneObjects = {};
  document.selection.reset();
  writeFileAtomically(model, R"({"images":[{"uri":"A.png"},{"uri":"a.png"}]})");
  auto& gltf = document.sources.front();
  gltf.fingerprint = FingerprintFileContent(model);
  gltf.dependencies.clear();
  for (const auto* name : {"A.png", "a.png"}) {
    const auto path = model.parent_path() / name;
    if (!fs::exists(path)) writeFileAtomically(path, name);
    gltf.dependencies.push_back({name, FingerprintFileContent(path)});
  }
  SaveReviewProject(project, document);
  const auto blocked = PreviewReviewHandoff(project, true);
  EXPECT_FALSE(blocked.ready);
  EXPECT_EQ(blocked.files.back().status, ReviewHandoffStatus::Unsupported);
  noPublication();
}

} // namespace
} // namespace container::util
