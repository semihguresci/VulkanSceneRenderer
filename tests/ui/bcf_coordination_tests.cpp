#include "Container/utility/BcfArchiveFiles.h"
#include "Container/utility/BcfArchiveMerge.h"
#include "Container/utility/BcfCoordination.h"
#include "Container/utility/ContentFingerprint.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {

namespace bcf = container::ui::bcf;
namespace fs = std::filesystem;
using container::util::FingerprintFileContent;
using container::ui::ViewpointSnapshotState;

struct CoordinationBcf : testing::Test {
  const fs::path directory = fs::temp_directory_path() /
      ("vsr-bcf-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const fs::path archive = directory / "check.bcfzip";
  ViewpointSnapshotState snapshot;
  bcf::BcfViewpointMarkup markup;

  void SetUp() override {
    ASSERT_TRUE(fs::create_directory(directory));
    snapshot.label = "Structure & services";
    snapshot.selectedBimGuid = "2n1$door00000000000000";
    snapshot.selectedBimSourceId = "ifc:4:arch#45";
    snapshot.additionalBimSelections.push_back({snapshot.selectedBimGuid, "ifc:3:mep#45"});
    snapshot.bimModelSourceFingerprints.push_back({std::string(64, 'b'), 15});
    markup.lines.push_back({.guid = "witness", .start = {1, 0, 0}, .end = {1, 0, 1}});
    markup.pins.push_back({.guid = "pin", .label = "Clearance", .hasLocation = true,
                           .ifcGuid = snapshot.selectedBimGuid, .sourceId = snapshot.selectedBimSourceId});
  }
  void TearDown() override { fs::remove_all(directory); }

  std::string save(std::string_view link = {}, std::string_view note = "Check ceiling",
                   std::string_view checkId = "check-01") {
    return bcf::SaveCoordinationTopic(archive, checkId, link, snapshot, markup, note);
  }
};

TEST_F(CoordinationBcf, StableUnorderedTopicAcrossRevisionsAndDistinctChecks) {
  const auto id = save();
  ASSERT_EQ(id.size(), 36u);
  EXPECT_EQ(id[14], '8');
  const auto original = FingerprintFileContent(archive);
  snapshot.selectedBimObjectIndex = 938;
  snapshot.selectedMeshNode = 17;
  EXPECT_EQ(save(id), id);
  EXPECT_EQ(FingerprintFileContent(archive), original);

  const auto entries = bcf::LoadBcfArchiveEntries(archive);
  ASSERT_TRUE(entries);
  const auto view = std::ranges::find_if(*entries, [](const auto& file) { return file.path.ends_with(".bcfv"); });
  ASSERT_NE(view, entries->end());
  const auto standard = bcf::ImportVisualizationInfo(view->bytes);
  ASSERT_TRUE(standard);
  ASSERT_EQ(standard->additionalBimSelections.size(), 1u);
  EXPECT_EQ(standard->selectedBimSourceId, "ifc:4:arch#45");
  EXPECT_EQ(standard->additionalBimSelections.front().sourceId, "ifc:3:mep#45");
  EXPECT_EQ(standard->selectedBimGuid, snapshot.selectedBimGuid);
  EXPECT_EQ(standard->additionalBimSelections.front().guid, snapshot.selectedBimGuid);

  snapshot.selectedBimSourceId = "ifc:3:mep#200";
  snapshot.additionalBimSelections.front().sourceId = "ifc:4:arch#811";
  markup.pins.front().sourceId = snapshot.selectedBimSourceId;
  markup.lines.front().end.y = 2;
  EXPECT_EQ(save(id, "Revised"), id);
  EXPECT_EQ(save({}, "Revised"), id);
  auto topic = bcf::LoadBcfArchive(archive);
  ASSERT_TRUE(topic);
  EXPECT_EQ(topic->markup.topic.guid, id);
  ASSERT_EQ(topic->viewpoints.size(), 2u);
  EXPECT_EQ(topic->markup.comments.size(), 2u);
  for (const auto& row : topic->viewpoints) {
    ASSERT_TRUE(row.snapshot);
    ASSERT_EQ(row.markup.lines.size(), 1u);
    ASSERT_EQ(row.markup.pins.size(), 1u);
  }
  EXPECT_NE(save({}, "Other check", "check-02"), id);
  const auto topics = bcf::LoadBcfProjectArchive(archive);
  ASSERT_TRUE(topics);
  EXPECT_EQ(topics->size(), 2u);
}

TEST_F(CoordinationBcf, PreservesReviewerEditsAttachmentsAndEarlierComments) {
  const auto id = save();
  auto files = bcf::LoadBcfArchiveEntries(archive);
  ASSERT_TRUE(files);
  const auto it = std::ranges::find(*files, id + "/markup.bcf", &bcf::BcfArchiveFile::path);
  ASSERT_NE(it, files->end());
  auto& xml = it->bytes;
  const auto status = xml.find("TopicStatus=\"Open\"");
  ASSERT_NE(status, std::string::npos);
  xml.replace(status, 18, "TopicStatus=\"Closed\"");
  const auto offset = xml.find("</Comments>");
  ASSERT_NE(offset, std::string::npos);
  xml.insert(offset,
      R"(<Comment Guid="00000000-0000-4040-a000-0000000000fb"><Date>2026-02-02T03:04:05Z</Date>)"
      R"(<Author>Reviewer</Author><Comment>Awaiting update</Comment></Comment>)");
  const std::string document("abc\0xyz", 7);
  files->push_back({id + "/site/notes.bin", document});
  files->push_back({"other-file.pdf", "root document"});
  const auto returned = directory / "return.bcfzip";
  ASSERT_TRUE(bcf::SaveMergedBcfArchive(*files, returned));

  const auto update = [&] {
    return bcf::SaveCoordinationTopic(returned, "check-01", id, snapshot, markup, "Recheck");
  };
  EXPECT_EQ(update(), id);
  const auto updated = FingerprintFileContent(returned);
  EXPECT_EQ(update(), id);
  EXPECT_EQ(FingerprintFileContent(returned), updated);
  auto topic = bcf::LoadBcfArchive(returned);
  ASSERT_TRUE(topic);
  EXPECT_EQ(topic->markup.topic.status, "Closed");
  EXPECT_EQ(topic->viewpoints.size(), 1u);
  ASSERT_EQ(topic->markup.comments.size(), 3u);
  for (const auto* note : {"Check ceiling", "Recheck", "Awaiting update"})
    EXPECT_NE(std::ranges::find(topic->markup.comments, note, &bcf::BcfComment::text), topic->markup.comments.end());
  const auto reopened = bcf::LoadBcfArchiveEntries(returned);
  ASSERT_TRUE(reopened);
  EXPECT_NE(std::ranges::find(*reopened, document, &bcf::BcfArchiveFile::bytes), reopened->end());
  EXPECT_NE(std::ranges::find(*reopened, "root document", &bcf::BcfArchiveFile::bytes), reopened->end());
}

TEST_F(CoordinationBcf, ANewClipPlaneAddsEvidenceWithoutAliasingTheOldView) {
  snapshot.clippingPlanes.emplace().emplace_back(0, 1, 0, 2);
  const auto id = save();
  snapshot.clippingPlanes->front().w = 3;
  EXPECT_EQ(save(id), id);
  const auto topic = bcf::LoadBcfArchive(archive);
  ASSERT_TRUE(topic);
  ASSERT_EQ(topic->viewpoints.size(), 2u);
  for (const auto& view : topic->viewpoints) {
    ASSERT_TRUE(view.snapshot);
    ASSERT_TRUE(view.snapshot->clippingPlanes);
    ASSERT_EQ(view.snapshot->clippingPlanes->size(), 1u);
  }
  EXPECT_NE(topic->viewpoints[0].snapshot->clippingPlanes->front().w,
            topic->viewpoints[1].snapshot->clippingPlanes->front().w);
}

TEST_F(CoordinationBcf, UnrelatedTopicWithCollidingUuidIsNeverClaimed) {
  const auto id = save();
  const auto path = directory / "unrelated.bcfzip";
  auto unrelated = snapshot;
  unrelated.selectedBimSourceId = "ifc:4:else#45";
  bcf::BcfTopicFolder folder;
  folder.markup.topic = {.guid = id, .title = "Authored elsewhere"};
  folder.viewpoints.push_back({.markup = {.guid = "another", .viewpointFile = "other.bcfv"},
                               .snapshot = unrelated});
  ASSERT_TRUE(bcf::SaveBcfArchive(folder, path));
  const auto before = FingerprintFileContent(path);
  EXPECT_THROW((void)bcf::SaveCoordinationTopic(path, "check-01", id, snapshot, markup, "Retry"),
               std::runtime_error);
  EXPECT_EQ(FingerprintFileContent(path), before);
}

TEST_F(CoordinationBcf, ConflictingReturnedCommentRequiresExplicitMergeAndLeavesArchiveAlone) {
  const auto id = save();
  const auto original = bcf::LoadBcfArchiveEntries(archive);
  ASSERT_TRUE(original);
  auto returned = *original;
  const auto it = std::ranges::find(returned, id + "/markup.bcf", &bcf::BcfArchiveFile::path);
  ASSERT_NE(it, returned.end());
  const auto position = it->bytes.find("Check ceiling");
  ASSERT_NE(position, std::string::npos);
  it->bytes.replace(position, 13, "Changed remotely");
  const auto path = directory / "conflict.bcfzip";
  ASSERT_TRUE(bcf::SaveMergedBcfArchive(returned, path));
  const auto originalHash = FingerprintFileContent(path);
  EXPECT_THROW((void)bcf::SaveCoordinationTopic(path, "check-01", id, snapshot, markup, "Check ceiling"),
               std::runtime_error);
  EXPECT_EQ(FingerprintFileContent(path), originalHash);
  const auto preview = bcf::MergeBcfArchiveEntries(returned, *original);
  ASSERT_EQ(preview.conflicts.size(), 1u);
  const std::array choices{bcf::BcfMergeChoice{preview.conflicts.front().key, bcf::BcfMergeSide::Left}};
  const auto resolved = bcf::MergeBcfArchiveEntries(returned, *original, choices);
  EXPECT_FALSE(resolved.files.empty());
}

TEST_F(CoordinationBcf, InvalidLinksAmbiguousPairsAndInvalidArchivesFailWithoutPublication) {
  const auto id = save();
  const auto original = FingerprintFileContent(archive);
  EXPECT_THROW(save(id, "Different", "other-check"), std::runtime_error);
  snapshot.additionalBimSelections.front().sourceId = "ifc:4:arch#90";
  EXPECT_THROW(save(id), std::runtime_error);
  snapshot.additionalBimSelections.front().sourceId = "#91";
  EXPECT_THROW(save(), std::runtime_error);
  snapshot.additionalBimSelections.front().sourceId = "ifc:3:new#91";
  EXPECT_THROW(save(id), std::runtime_error);
  EXPECT_EQ(FingerprintFileContent(archive), original);
  const auto invalid = directory / "invalid.bcfzip";
  std::ofstream(invalid) << "not a BCF archive";
  const auto before = FingerprintFileContent(invalid);
  EXPECT_THROW((void)bcf::SaveCoordinationTopic(invalid, "check-01", {}, snapshot, markup, "Test"),
               std::runtime_error);
  EXPECT_EQ(FingerprintFileContent(invalid), before);
}

TEST_F(CoordinationBcf, StandaloneReopenRequiresExactSourceKeyAndFingerprintForBothProducts) {
  auto& second = snapshot.additionalBimSelections.front();
  second.guid = "4n1$window000000000000";
  second.sourceId = "ifc:4:arch#46";
  save();
  const auto topic = bcf::LoadBcfArchive(archive);
  ASSERT_TRUE(topic);
  ASSERT_EQ(topic->viewpoints.size(), 1u);
  ASSERT_TRUE(topic->viewpoints.front().snapshot);
  auto saved = *topic->viewpoints.front().snapshot;
  const auto& fingerprints = snapshot.bimModelSourceFingerprints;
  const auto pair = bcf::StandaloneCoordinationPair(saved, "arch", fingerprints);
  ASSERT_TRUE(pair);
  EXPECT_EQ((*pair)[0].sourceId, "#45");
  EXPECT_EQ((*pair)[1].sourceId, "#46");
  EXPECT_FALSE(bcf::StandaloneCoordinationPair(saved, "other", fingerprints));
  EXPECT_FALSE(bcf::StandaloneCoordinationPair(saved, "arch", {}));
  saved.additionalBimSelections.front().sourceId = "ifc:3:mep#46";
  EXPECT_FALSE(bcf::StandaloneCoordinationPair(saved, "arch", fingerprints));
  saved.additionalBimSelections.front() = second;
  ++saved.bimModelSourceFingerprints.front().byteSize;
  EXPECT_FALSE(bcf::StandaloneCoordinationPair(saved, "arch", fingerprints));
}

}  // namespace
