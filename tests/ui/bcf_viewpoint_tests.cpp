#include "Container/renderer/bim/BimCoordinationOverlay.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/utility/BcfArchiveMerge.h"
#include "Container/utility/BcfViewpoint.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/GuiManager.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <miniz/miniz.h>

namespace {

container::ui::ViewpointSnapshotState sampleSnapshot() {
  container::ui::ViewpointSnapshotState snapshot{};
  snapshot.label = "Door review";
  snapshot.camera.position = {1.0f, 2.0f, 3.0f};
  snapshot.camera.rotationDegrees = {-15.0f, 45.0f, 0.0f};
  snapshot.camera.scale = {1.0f, 1.0f, 1.0f};
  snapshot.selectedMeshNode = 12u;
  snapshot.selectedBimObjectIndex = 34u;
  snapshot.selectedBimGuid = "2n1$example";
  snapshot.selectedBimType = "IfcDoor";
  snapshot.selectedBimSourceId = "#42";
  snapshot.bimModelPath = "models/example.ifc";
  snapshot.bimFilter.typeFilterEnabled = true;
  snapshot.bimFilter.type = "IfcDoor";
  snapshot.bimFilter.storeyFilterEnabled = true;
  snapshot.bimFilter.storey = "Level 01";
  snapshot.bimFilter.statusFilterEnabled = true;
  snapshot.bimFilter.status = "Existing";
  snapshot.bimFilter.isolateSelection = true;
  snapshot.bimFilter.disciplinePreset =
      container::renderer::BimDisciplinePreset::MepXray;
  snapshot.phaseTimeline.enabled = true;
  snapshot.phaseTimeline.activePhaseIndex = 2u;
  snapshot.phaseTimeline.showExisting = true;
  snapshot.phaseTimeline.showNew = false;
  snapshot.phaseTimeline.showDemolished = true;
  snapshot.phaseTimeline.ghostFuture = true;
  return snapshot;
}

std::vector<std::string> archiveEntryNames(const std::filesystem::path& path) {
  std::vector<std::string> names;
  mz_zip_archive zip{};
  const std::string archivePath = path.string();
  if (!mz_zip_reader_init_file(&zip, archivePath.c_str(), 0)) {
    return names;
  }

  const mz_uint fileCount = mz_zip_reader_get_num_files(&zip);
  names.reserve(fileCount);
  for (mz_uint i = 0; i < fileCount; ++i) {
    mz_zip_archive_file_stat stat{};
    if (mz_zip_reader_is_file_a_directory(&zip, i) ||
        !mz_zip_reader_file_stat(&zip, i, &stat)) {
      continue;
    }
    names.emplace_back(stat.m_filename);
  }
  mz_zip_reader_end(&zip);
  return names;
}

namespace bcf = container::ui::bcf;

struct ProjectTopicSample {
  std::string_view guid;
  std::string_view title;
  std::string_view status;
  std::string_view viewpointGuid;
  std::string_view componentGuid;
  std::string_view sourceId;
  std::string_view commentGuid;
  std::string_view author;
  std::string_view comment;
  int position;
  std::array<unsigned char, 3> snapshotColor;
  container::ui::ViewpointProjectionState projection;
};

constexpr std::array kProjectTopics{
    ProjectTopicSample{
        "30cc9e12-7d99-44af-8863-d37671e8822c", "Door review", "Open",
        "4fc0f7a6-ae4b-49f7-82ff-d9ab72835be3", "2n1$door00000000000000", "#42",
        "ba357dfe-6440-49f7-96b5-e9daf24b4222", "Reviewer", "Check door clearance.",
        2, {220, 35, 15}, {.verticalFieldOfViewDegrees = 53.0f}},
    ProjectTopicSample{
        "e0191988-24a4-45f0-9a2a-3d467cf859ea", "Window review", "Resolved",
        "99792027-76b0-4ec2-a4bf-4b4872411c54", "4n1$window000000000000", "#43",
        "ca72bbb4-e105-4942-8ac8-104316e77534", "Architect", "Frame depth confirmed.",
        10, {15, 180, 115},
        {.orthographic = true, .orthographicViewHeight = 7.25f, .aspectRatio = 1.75f}},
};
constexpr std::string_view kAdditionalComponent = "3n1$coord0000000000000";

std::string projectFile(const ProjectTopicSample& topic, std::string_view file) {
  return std::format("{}/{}", topic.guid, file);
}

std::string snapshotBytes(const ProjectTopicSample& topic) {
  size_t size = 0;
  void* pixels = tdefl_write_image_to_png_file_in_memory(
      topic.snapshotColor.data(), 1, 1, 3, &size);
  if (pixels == nullptr) {
    ADD_FAILURE() << "Could not encode BCF snapshot fixture";
    return {};
  }
  std::string bytes(static_cast<const char*>(pixels), size);
  mz_free(pixels);
  return bytes;
}

struct ArchiveFixtureFile {
  std::string name;
  std::string bytes;
};

std::vector<ArchiveFixtureFile> makeProjectArchiveFixture() {
  std::vector<ArchiveFixtureFile> files;
  for (const ProjectTopicSample& topic : kProjectTopics) {
    // Exercise the 2.1 root-level and 3.0 topic-level archive layouts without
    // relying on the production XML exporter to construct either input.
    const std::string markup = topic.guid == kProjectTopics.front().guid ? std::format(R"xml(
<Markup>
  <Topic Guid="{}" TopicStatus="{}">
    <Title>{}</Title>
    <CreationDate>2026-05-03T12:00:00Z</CreationDate><CreationAuthor>{}</CreationAuthor>
  </Topic>
  <Comment Guid="{}">
    <Date>2026-05-03T12:00:00Z</Date><Author>{}</Author><Comment>{}</Comment>
    <Viewpoint Guid="{}"/>
  </Comment>
  <Viewpoints Guid="{}"><Viewpoint>review.bcfv</Viewpoint><Snapshot>preview.png</Snapshot></Viewpoints>
</Markup>)xml", topic.guid, topic.status, topic.title, topic.author, topic.commentGuid,
    topic.author, topic.comment, topic.viewpointGuid, topic.viewpointGuid) : std::format(R"xml(
<Markup>
  <Topic Guid = '{}' TopicStatus="{}" TopicType="Issue">
    <Title>{}</Title>
    <CreationDate>2026-05-03T12:00:00Z</CreationDate><CreationAuthor>{}</CreationAuthor>
    <Comments>
      <Comment Guid="{}">
        <Date>2026-05-03T12:00:00Z</Date><Author>{}</Author><Comment>{}</Comment>
        <Viewpoint Guid="{}"/>
      </Comment>
    </Comments>
    <Viewpoints>
      <ViewPoint Guid="{}"><Viewpoint>review.bcfv</Viewpoint><Snapshot>preview.png</Snapshot></ViewPoint>
    </Viewpoints>
  </Topic>
</Markup>)xml", topic.guid, topic.status, topic.title, topic.author,
      topic.commentGuid, topic.author, topic.comment, topic.viewpointGuid, topic.viewpointGuid);
    files.push_back({projectFile(topic, "markup.bcf"), markup});
    const std::string_view camera = topic.projection.orthographic ? "OrthogonalCamera" : "PerspectiveCamera";
    const std::string lens = topic.projection.orthographic
        ? std::format("<ViewToWorldScale>{}</ViewToWorldScale><AspectRatio>{}</AspectRatio>",
                      topic.projection.orthographicViewHeight, topic.projection.aspectRatio)
        : std::format("<FieldOfView>{}</FieldOfView>", topic.projection.verticalFieldOfViewDegrees);
    files.push_back({projectFile(topic, "review.bcfv"), std::format(R"xml(
<VisualizationInfo Guid="{}">
  <Components>
    <Selection>
      <Component IfcGuid="{}"><AuthoringToolId>{}</AuthoringToolId></Component>
      <Component IfcGuid="{}"/>
    </Selection>
    <Visibility DefaultVisibility="true"/>
  </Components>
  <{}>
    <CameraViewPoint><X>{}</X><Y>{}</Y><Z>{}</Z></CameraViewPoint>
    <CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>
    <CameraUpVector><X>0</X><Y>1</Y><Z>0</Z></CameraUpVector>
    {}
  </{}>
  <ContainerMarkup Guid="{}">
    <Pin Label="{}" IfcGuid="{}" AuthoringToolId="{}">
      <Location><X>{}</X><Y>2</Y><Z>3</Z></Location>
    </Pin>
  </ContainerMarkup>
</VisualizationInfo>)xml", topic.viewpointGuid, topic.componentGuid, topic.sourceId,
    kAdditionalComponent, camera, topic.position, topic.position + 1, topic.position + 2,
    lens, camera, topic.viewpointGuid, topic.title,
    topic.componentGuid, topic.sourceId, topic.position + 4)});
    files.push_back({projectFile(topic, "preview.png"), snapshotBytes(topic)});
  }
  return files;
}

bool writeArchiveFixture(const std::filesystem::path& path,
                         std::span<const ArchiveFixtureFile> files) {
  mz_zip_archive zip{};
  const std::string archivePath = path.string();
  if (!mz_zip_writer_init_file(&zip, archivePath.c_str(), 0)) {
    return false;
  }
  const bool added = std::ranges::all_of(files, [&](const auto& file) {
    return mz_zip_writer_add_mem(&zip, file.name.c_str(), file.bytes.data(),
                                 file.bytes.size(), MZ_BEST_COMPRESSION) != 0;
  });
  const bool finalized = added && mz_zip_writer_finalize_archive(&zip);
  return mz_zip_writer_end(&zip) && finalized;
}

void expectProjectTopic(const bcf::BcfTopicFolder& actual,
                        const ProjectTopicSample& expected) {
  SCOPED_TRACE(expected.guid);
  EXPECT_EQ(actual.markup.topic.guid, expected.guid);
  EXPECT_EQ(actual.markup.topic.title, expected.title);
  EXPECT_EQ(actual.markup.topic.status, expected.status);
  ASSERT_EQ(actual.markup.comments.size(), 1u);
  const auto& comment = actual.markup.comments.front();
  EXPECT_EQ(comment.guid, expected.commentGuid);
  EXPECT_EQ(comment.date, "2026-05-03T12:00:00Z");
  EXPECT_EQ(comment.author, expected.author);
  EXPECT_EQ(comment.text, expected.comment);
  EXPECT_EQ(comment.viewpointGuid, expected.viewpointGuid);

  ASSERT_EQ(actual.markup.viewpoints.size(), 1u);
  ASSERT_EQ(actual.viewpoints.size(), 1u);
  const auto& viewpoint = actual.viewpoints.front();
  EXPECT_EQ(viewpoint.markup.guid, expected.viewpointGuid);
  EXPECT_EQ(viewpoint.markup.viewpointFile, "review.bcfv");
  EXPECT_EQ(viewpoint.markup.snapshotFile, "preview.png");
  ASSERT_TRUE(viewpoint.snapshot);
  EXPECT_EQ(viewpoint.snapshot->camera.position,
            glm::vec3(expected.position, expected.position + 2, -(expected.position + 1)));
  EXPECT_EQ(viewpoint.snapshot->selectedBimGuid, expected.componentGuid);
  EXPECT_EQ(viewpoint.snapshot->selectedBimSourceId, expected.sourceId);
  ASSERT_EQ(viewpoint.snapshot->additionalBimSelections.size(), 1u);
  EXPECT_EQ(viewpoint.snapshot->additionalBimSelections.front().guid, kAdditionalComponent);
  ASSERT_TRUE(viewpoint.snapshot->projection);
  const auto& projection = *viewpoint.snapshot->projection;
  EXPECT_EQ(projection.orthographic, expected.projection.orthographic);
  EXPECT_FLOAT_EQ(projection.aspectRatio, expected.projection.aspectRatio);
  if (projection.orthographic) {
    EXPECT_FLOAT_EQ(projection.orthographicViewHeight, expected.projection.orthographicViewHeight);
  } else {
    EXPECT_FLOAT_EQ(projection.verticalFieldOfViewDegrees, expected.projection.verticalFieldOfViewDegrees);
  }
  ASSERT_TRUE(viewpoint.snapshotImage);
  EXPECT_EQ(*viewpoint.snapshotImage, snapshotBytes(expected));

  ASSERT_EQ(viewpoint.markup.pins.size(), 1u);
  const auto& pin = viewpoint.markup.pins.front();
  EXPECT_EQ(pin.guid, bcf::StablePinGuid(expected.componentGuid, expected.sourceId, expected.guid));
  EXPECT_TRUE(pin.hasLocation);
  EXPECT_EQ(pin.label, expected.title);
  EXPECT_EQ(pin.ifcGuid, expected.componentGuid);
  EXPECT_EQ(pin.sourceId, expected.sourceId);
  EXPECT_EQ(pin.location, glm::vec3(expected.position + 4, 2, 3));

  const auto issuePins = container::renderer::exportBcfPinsAsIssueOverlayMarkers(actual.markup);
  ASSERT_EQ(issuePins.size(), 1u);
  EXPECT_EQ(issuePins.front().position, pin.location);
  EXPECT_EQ(issuePins.front().ifcGuid, expected.componentGuid);
  EXPECT_EQ(issuePins.front().sourceId, expected.sourceId);
}

void expectProjectTopics(std::span<const bcf::BcfTopicFolder> topics) {
  ASSERT_EQ(topics.size(), kProjectTopics.size());
  for (const auto& expected : kProjectTopics) {
    const auto topic = std::ranges::find_if(topics, [&](const auto& candidate) {
      return candidate.markup.topic.guid == expected.guid;
    });
    ASSERT_NE(topic, topics.end()) << expected.guid;
    ASSERT_NO_FATAL_FAILURE(expectProjectTopic(*topic, expected));
  }
}

struct ReturnedReviewSample {
  ProjectTopicSample addition;
  std::string_view sharedComment;
  std::string_view addedCommentDate;
};

constexpr std::array kReturnedReviews{
    ReturnedReviewSample{
        {"30cc9e12-7d99-44af-8863-d37671e8822c", "Door review", "InProgress",
         "8df20f06-50ea-4544-91ff-32a5e0ad6274", "2n1$east00000000000000", "#44",
         "c5fd2905-349d-4136-893a-c0f2d4fa056c", "East reviewer",
         "East swing needs a larger clearance.", 5, {10, 44, 173}, {}},
        "Leave the threshold action open.", "2026-05-04T10:15:00Z"},
    ReturnedReviewSample{
        {"30cc9e12-7d99-44af-8863-d37671e8822c", "Door clearance review", "Closed",
         "1233362e-ce51-4cd7-9edc-9333cb7265be", "2n1$west00000000000000", "#45",
         "ac43b915-56dc-4a9e-be33-12f2f566bb44", "West reviewer",
         "West jamb matches the revised model.", 7, {200, 137, 19}, {}},
        "Close the threshold action.", "2026-05-04T12:25:00Z"},
};

std::vector<ArchiveFixtureFile> makeReturnedReviewFixture(size_t index) {
  const auto& base = kProjectTopics.front();
  const auto& review = kReturnedReviews[index];
  const auto& added = review.addition;
  auto files = makeProjectArchiveFixture();
  files.front().bytes = std::format(R"xml(
<Markup>
  <Topic Guid="{}" TopicType="Issue" TopicStatus="{}">
    <Title>{}</Title>
    <CreationDate>2026-05-03T12:00:00Z</CreationDate>
    <CreationAuthor>{}</CreationAuthor>
    <Description>Verify the opening and threshold on the model.</Description>
    <Comments>
      <Comment Guid="{}">
        <Date>2026-05-03T12:00:00Z</Date><Author>{}</Author>
        <Comment>{}</Comment><Viewpoint Guid="{}"/>
        <ModifiedDate>2026-05-04T08:00:00Z</ModifiedDate><ModifiedAuthor>Coordinator</ModifiedAuthor>
      </Comment>
      <Comment Guid="{}">
        <Date>{}</Date><Author>{}</Author>
        <Comment>{}</Comment><Viewpoint Guid="{}"/>
      </Comment>
    </Comments>
    <Viewpoints>
      <ViewPoint Guid="{}"><Viewpoint>review.bcfv</Viewpoint><Snapshot>preview.png</Snapshot></ViewPoint>
      <ViewPoint Guid="{}"><Viewpoint>notes/review.bcfv</Viewpoint><Snapshot>notes/preview.png</Snapshot></ViewPoint>
    </Viewpoints>
  </Topic>
</Markup>)xml",
      base.guid, added.status, added.title, base.author, base.commentGuid, base.author,
      review.sharedComment, base.viewpointGuid, added.commentGuid, review.addedCommentDate,
      added.author, added.comment, added.viewpointGuid, base.viewpointGuid, added.viewpointGuid);
  files.push_back({projectFile(added, "notes/review.bcfv"), std::format(R"xml(
<VisualizationInfo Guid="{}">
  <Components>
    <Selection><Component IfcGuid="{}"><AuthoringToolId>{}</AuthoringToolId></Component></Selection>
  </Components>
  <PerspectiveCamera>
    <CameraViewPoint><X>{}</X><Y>3</Y><Z>4</Z></CameraViewPoint>
    <CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>
    <CameraUpVector><X>0</X><Y>1</Y><Z>0</Z></CameraUpVector>
    <FieldOfView>55</FieldOfView><AspectRatio>1.5</AspectRatio>
  </PerspectiveCamera>
</VisualizationInfo>)xml",
      added.viewpointGuid, added.componentGuid, added.sourceId, added.position)});
  files.push_back({projectFile(added, "notes/preview.png"), snapshotBytes(added)});
  files.push_back({"bcf.version", "<Version VersionId=\"3.0\"/>"});
  if (index != 0) std::ranges::reverse(files);
  return files;
}

std::optional<std::string> readArchiveFixtureEntry(const std::filesystem::path& path,
                                                   const std::string& entry) {
  mz_zip_archive zip{};
  if (!mz_zip_reader_init_file(&zip, path.string().c_str(), 0)) return std::nullopt;
  size_t size = 0;
  void* data = mz_zip_reader_extract_file_to_heap(&zip, entry.c_str(), &size, 0);
  std::optional<std::string> result;
  if (data) result.emplace(static_cast<const char*>(data), size);
  mz_free(data);
  mz_zip_reader_end(&zip);
  return result;
}

void expectResolvedReviewArchive(const std::filesystem::path& path) {
  std::string error;
  const auto archive = bcf::LoadBcfProjectArchive(path, &error);
  ASSERT_TRUE(archive) << error;
  ASSERT_EQ(archive->size(), 2u);
  const auto findTopic = [&](std::string_view guid) {
    return std::ranges::find_if(*archive, [guid](const auto& topic) {
      return topic.markup.topic.guid == guid;
    });
  };
  const auto& base = kProjectTopics.front();
  const auto reviewed = findTopic(base.guid);
  ASSERT_NE(reviewed, archive->end());
  EXPECT_EQ(reviewed->markup.topic.status, kReturnedReviews.back().addition.status);
  EXPECT_EQ(reviewed->markup.topic.title, kReturnedReviews.back().addition.title);
  EXPECT_EQ(reviewed->markup.topic.creationAuthor, base.author);
  EXPECT_EQ(reviewed->markup.topic.creationDate, "2026-05-03T12:00:00Z");
  ASSERT_EQ(reviewed->markup.comments.size(), 3u);
  ASSERT_EQ(reviewed->viewpoints.size(), 3u);

  const auto file = readArchiveFixtureEntry(path, projectFile(base, "markup.bcf"));
  ASSERT_TRUE(file);
  EXPECT_NE(file->find("Verify the opening and threshold on the model."), std::string::npos);
  EXPECT_NE(file->find("2026-05-04T08:00:00Z"), std::string::npos);
  EXPECT_NE(file->find("Coordinator"), std::string::npos);
  const auto findComment = [&](std::string_view guid) {
    return std::ranges::find_if(reviewed->markup.comments, [guid](const auto& comment) {
      return comment.guid == guid;
    });
  };
  const auto shared = findComment(base.commentGuid);
  ASSERT_NE(shared, reviewed->markup.comments.end());
  EXPECT_EQ(shared->text, kReturnedReviews.front().sharedComment);
  EXPECT_EQ(shared->viewpointGuid, base.viewpointGuid);
  EXPECT_EQ(shared->date, "2026-05-03T12:00:00Z");

  std::array<std::string, 2> viewpointPaths, snapshotPaths;
  for (size_t i = 0; i < kReturnedReviews.size(); ++i) {
    const auto& review = kReturnedReviews[i];
    const auto& witness = review.addition;
    SCOPED_TRACE(witness.author);
    const auto comment = findComment(witness.commentGuid);
    ASSERT_NE(comment, reviewed->markup.comments.end());
    EXPECT_EQ(comment->author, witness.author);
    EXPECT_EQ(comment->date, review.addedCommentDate);
    EXPECT_EQ(comment->text, witness.comment);
    EXPECT_EQ(comment->viewpointGuid, witness.viewpointGuid);

    const auto viewpoint = std::ranges::find_if(reviewed->viewpoints, [&](const auto& entry) {
      return entry.markup.guid == witness.viewpointGuid;
    });
    ASSERT_NE(viewpoint, reviewed->viewpoints.end());
    ASSERT_TRUE(viewpoint->snapshot);
    EXPECT_EQ(viewpoint->snapshot->selectedBimGuid, witness.componentGuid);
    EXPECT_EQ(viewpoint->snapshot->selectedBimSourceId, witness.sourceId);
    EXPECT_EQ(viewpoint->snapshot->camera.position.x, witness.position);
    ASSERT_TRUE(viewpoint->snapshotImage);
    EXPECT_EQ(*viewpoint->snapshotImage, snapshotBytes(witness));
    viewpointPaths[i] = viewpoint->markup.viewpointFile;
    snapshotPaths[i] = viewpoint->markup.snapshotFile;
    EXPECT_EQ(std::filesystem::path(viewpointPaths[i]).parent_path().generic_string(), "notes");
    EXPECT_EQ(std::filesystem::path(snapshotPaths[i]).parent_path().generic_string(), "notes");
    const auto rawSnapshot = readArchiveFixtureEntry(path, projectFile(base, snapshotPaths[i]));
    ASSERT_TRUE(rawSnapshot);
    EXPECT_EQ(*rawSnapshot, snapshotBytes(witness));
  }
  EXPECT_NE(viewpointPaths[0], viewpointPaths[1]);
  EXPECT_NE(snapshotPaths[0], snapshotPaths[1]);
  EXPECT_TRUE(std::ranges::any_of(viewpointPaths, [](const auto& path) {
    return path == "notes/review.bcfv";
  }));
  EXPECT_TRUE(std::ranges::any_of(snapshotPaths, [](const auto& path) {
    return path == "notes/preview.png";
  }));

  const auto untouched = findTopic(kProjectTopics.back().guid);
  ASSERT_NE(untouched, archive->end());
  expectProjectTopic(*untouched, kProjectTopics.back());
}

constexpr std::array<std::string_view, 2> kLocalDocumentGuids{
    "87041f1e-ae3c-47f6-ad46-dd3acb987052",
    "922aed2f-ece6-47cf-a42c-c089745f8152"};
const std::array<std::string, 2> kLocalDocumentBytes{
    std::string("east\0note", 9), std::string("west\0note", 9)};

std::vector<ArchiveFixtureFile> makeLocalDocumentFixture(size_t index) {
  auto files = makeProjectArchiveFixture();
  auto& markup = files.front().bytes;
  markup.insert(markup.find("</Topic>"), std::format(R"xml(
    <DocumentReference Guid="{}" isExternal="false">
      <ReferencedDocument>attachments/site-note.bin</ReferencedDocument>
      <Description>{}</Description>
    </DocumentReference>
  )xml", kLocalDocumentGuids[index], kReturnedReviews[index].addition.author));
  files.push_back({projectFile(kProjectTopics.front(), "attachments/site-note.bin"),
                   kLocalDocumentBytes[index]});
  // Independent topic-local data remains at its original path.
  const auto& topic = kProjectTopics.back();
  const auto secondMarkup = std::ranges::find_if(files, [&](const auto& entry) {
    return entry.name == projectFile(topic, "markup.bcf");
  });
  if (secondMarkup == files.end()) {
    ADD_FAILURE() << "Second fixture topic is missing";
    return {};
  }
  secondMarkup->bytes = std::format(R"xml(
<Markup>
  <Topic Guid="{}" TopicType="Issue" TopicStatus="{}">
    <Title>{}</Title>
    <CreationDate>2026-05-03T12:00:00Z</CreationDate><CreationAuthor>{}</CreationAuthor>
  </Topic>
  <Comment Guid="{}">
    <Date>2026-05-03T12:00:00Z</Date><Author>{}</Author><Comment>{}</Comment>
    <Viewpoint Guid="{}"/>
  </Comment>
  <Viewpoints Guid="{}"><Viewpoint>review.bcfv</Viewpoint><Snapshot>preview.png</Snapshot></Viewpoints>
</Markup>)xml",
      topic.guid, topic.status, topic.title, topic.author, topic.commentGuid,
      topic.author, topic.comment, topic.viewpointGuid, topic.viewpointGuid);
  files.push_back({projectFile(topic, "references/original-note.txt"), "Inspection record for the second topic.\n"});
  files.push_back({"bcf.version", "<Version VersionId=\"2.1\"/>"});
  return files;
}

class BcfProjectArchiveTest : public ::testing::Test {
protected:
  void SetUp() override {
    const auto time = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() /
                      std::format("container-bcf-project-{}", time);
    ASSERT_TRUE(std::filesystem::create_directory(path));
    directory = path;
  }

  void TearDown() override {
    if (!directory.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(directory, ignored);
    }
  }

  std::filesystem::path directory;
};

}  // namespace

TEST_F(BcfProjectArchiveTest, MergesReturnedReviewsWithExplicitChoicesAndPreservesBothInputs) {
  using container::util::FingerprintFileContent;
  const auto first = directory / "east-returned.bcfzip";
  const auto second = directory / "west-returned.bcfzip";
  const auto output = directory / "resolved.bcfzip";
  ASSERT_TRUE(writeArchiveFixture(first, makeReturnedReviewFixture(0)));
  ASSERT_TRUE(writeArchiveFixture(second, makeReturnedReviewFixture(1)));
  const auto firstFingerprint = FingerprintFileContent(first);
  const auto secondFingerprint = FingerprintFileContent(second);
  std::string error;
  const auto left = bcf::LoadBcfArchiveEntries(first, &error);
  ASSERT_TRUE(left) << error;
  const auto right = bcf::LoadBcfArchiveEntries(second, &error);
  ASSERT_TRUE(right) << error;

  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    const auto& a = reverse ? *right : *left;
    const auto& b = reverse ? *left : *right;
    const auto preview = bcf::MergeBcfArchiveEntries(a, b);
    EXPECT_FALSE(preview.added.empty());
    EXPECT_FALSE(preview.unchanged.empty());
    EXPECT_TRUE(preview.unresolved.empty());
    EXPECT_TRUE(preview.files.empty());
    ASSERT_EQ(preview.conflicts.size(), 3u);
    std::vector<bcf::BcfMergeChoice> choices;
    for (const auto& conflict : preview.conflicts) {
      EXPECT_FALSE(conflict.location.empty());
      const bool status = conflict.key.ends_with("/@TopicStatus");
      const bool title = conflict.key.ends_with("/Title");
      ASSERT_TRUE(status || title || conflict.key.ends_with("/Comment")) << conflict.key;
      const std::string_view firstValue = status ? kReturnedReviews[0].addition.status
                                               : title ? kReturnedReviews[0].addition.title
                                                  : kReturnedReviews[0].sharedComment;
      const std::string_view secondValue = status ? kReturnedReviews[1].addition.status
                                                : title ? kReturnedReviews[1].addition.title
                                                   : kReturnedReviews[1].sharedComment;
      EXPECT_NE(conflict.left.find(reverse ? secondValue : firstValue), std::string::npos);
      EXPECT_NE(conflict.right.find(reverse ? firstValue : secondValue), std::string::npos);
      // Select the west topic fields and the east edit to the shared comment.
      choices.push_back({conflict.key, (status || title) != reverse ? bcf::BcfMergeSide::Right
                                                                  : bcf::BcfMergeSide::Left});
    }

    const auto partial = bcf::MergeBcfArchiveEntries(a, b, std::span(choices).first(1));
    EXPECT_TRUE(partial.files.empty());
    const auto resolved = bcf::MergeBcfArchiveEntries(a, b, choices);
    ASSERT_FALSE(resolved.files.empty());
    ASSERT_TRUE(resolved.unresolved.empty());
    const auto destination = reverse ? directory / "resolved-reversed.bcfzip" : output;
    ASSERT_TRUE(bcf::SaveMergedBcfArchive(resolved.files, destination, &error)) << error;
    ASSERT_NO_FATAL_FAILURE(expectResolvedReviewArchive(destination));

    const auto outputFingerprint = FingerprintFileContent(destination);
    EXPECT_FALSE(bcf::SaveMergedBcfArchive(resolved.files, destination, &error));
    EXPECT_EQ(FingerprintFileContent(destination), outputFingerprint);
    EXPECT_FALSE(bcf::SaveMergedBcfArchive(resolved.files, first, &error));
    EXPECT_FALSE(bcf::SaveMergedBcfArchive(resolved.files, second, &error));
  }

  const auto alreadyMerged = bcf::LoadBcfArchiveEntries(output, &error);
  ASSERT_TRUE(alreadyMerged) << error;
  const auto replayPreview = bcf::MergeBcfArchiveEntries(*alreadyMerged, *left);
  ASSERT_TRUE(replayPreview.unresolved.empty());
  ASSERT_EQ(replayPreview.conflicts.size(), 2u);
  std::vector<bcf::BcfMergeChoice> preserveResolution;
  for (const auto& conflict : replayPreview.conflicts) {
    ASSERT_TRUE(conflict.key.ends_with("/@TopicStatus") || conflict.key.ends_with("/Title"))
        << conflict.key;
    preserveResolution.push_back({conflict.key, bcf::BcfMergeSide::Left});
  }
  const auto replay = bcf::MergeBcfArchiveEntries(*alreadyMerged, *left, preserveResolution);
  ASSERT_FALSE(replay.files.empty());
  const auto replayPath = directory / "reapplied.bcfzip";
  ASSERT_TRUE(bcf::SaveMergedBcfArchive(replay.files, replayPath, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(expectResolvedReviewArchive(replayPath));
  for (const auto& path : {directory / "resolved-reversed.bcfzip", replayPath}) {
    const auto entries = bcf::LoadBcfArchiveEntries(path, &error);
    ASSERT_TRUE(entries) << error;
    EXPECT_TRUE(std::ranges::equal(*entries, *alreadyMerged, {},
                                   &bcf::BcfArchiveFile::path, &bcf::BcfArchiveFile::path));
  }
  EXPECT_EQ(FingerprintFileContent(first), firstFingerprint);
  EXPECT_EQ(FingerprintFileContent(second), secondFingerprint);
}

TEST_F(BcfProjectArchiveTest, PreservesAndRewritesCollidingLocalDocumentReferences) {
  const auto first = directory / "local-east.bcfzip";
  const auto second = directory / "local-west.bcfzip";
  const auto output = directory / "local-merged.bcfzip";
  ASSERT_TRUE(writeArchiveFixture(first, makeLocalDocumentFixture(0)));
  ASSERT_TRUE(writeArchiveFixture(second, makeLocalDocumentFixture(1)));
  std::string error;
  const auto left = bcf::LoadBcfArchiveEntries(first, &error);
  ASSERT_TRUE(left) << error;
  const auto right = bcf::LoadBcfArchiveEntries(second, &error);
  ASSERT_TRUE(right) << error;
  const auto result = bcf::MergeBcfArchiveEntries(*left, *right);
  ASSERT_TRUE(result.unresolved.empty());
  ASSERT_TRUE(result.conflicts.empty());
  ASSERT_FALSE(result.files.empty());
  ASSERT_TRUE(bcf::SaveMergedBcfArchive(result.files, output, &error)) << error;

  const auto& topic = kProjectTopics.front();
  const auto markup = readArchiveFixtureEntry(output, projectFile(topic, "markup.bcf"));
  ASSERT_TRUE(markup);
  std::array<std::string, 2> relativePaths;
  for (size_t i = 0; i < kLocalDocumentGuids.size(); ++i) {
    const auto guid = markup->find(kLocalDocumentGuids[i]);
    ASSERT_NE(guid, std::string::npos);
    const auto closeReference = markup->find("</DocumentReference>", guid);
    ASSERT_NE(closeReference, std::string::npos);
    constexpr std::string_view pathTag = "<ReferencedDocument>";
    const auto start = markup->find(pathTag, guid);
    ASSERT_LT(start, closeReference);
    const auto end = markup->find("</ReferencedDocument>", start);
    ASSERT_LT(end, closeReference);
    relativePaths[i] = markup->substr(start + pathTag.size(), end - start - pathTag.size());
    const auto document = readArchiveFixtureEntry(output, projectFile(topic, relativePaths[i]));
    ASSERT_TRUE(document) << relativePaths[i];
    EXPECT_EQ(*document, kLocalDocumentBytes[i]);
    EXPECT_EQ(std::filesystem::path(relativePaths[i]).parent_path().generic_string(), "attachments");
  }
  EXPECT_NE(relativePaths[0], relativePaths[1]);
  EXPECT_TRUE(std::ranges::any_of(relativePaths, [](const auto& path) {
    return path == "attachments/site-note.bin";
  }));
  const auto untouched = readArchiveFixtureEntry(
      output, projectFile(kProjectTopics.back(), "references/original-note.txt"));
  ASSERT_TRUE(untouched);
  EXPECT_EQ(*untouched, "Inspection record for the second topic.\n");
  const auto reopened = bcf::LoadBcfProjectArchive(output, &error);
  ASSERT_TRUE(reopened) << error;
  expectProjectTopics(*reopened);
}

TEST_F(BcfProjectArchiveTest, MergeLeavesInvalidReviewUnresolved) {
  const auto first = directory / "valid-review.bcfzip";
  const auto second = directory / "incomplete-review.bcfzip";
  auto incomplete = makeReturnedReviewFixture(1);
  const auto removed = std::erase_if(incomplete, [](const auto& entry) {
    return entry.name == projectFile(kProjectTopics.front(), "notes/preview.png");
  });
  ASSERT_EQ(removed, 1u);
  ASSERT_TRUE(writeArchiveFixture(first, makeReturnedReviewFixture(0)));
  ASSERT_TRUE(writeArchiveFixture(second, incomplete));
  std::string error;
  const auto left = bcf::LoadBcfArchiveEntries(first, &error);
  ASSERT_TRUE(left) << error;
  const auto right = bcf::LoadBcfArchiveEntries(second, &error);
  ASSERT_TRUE(right) << error;
  const auto preview = bcf::MergeBcfArchiveEntries(*left, *right);
  EXPECT_FALSE(preview.unresolved.empty());
  EXPECT_TRUE(preview.files.empty());
  std::vector<bcf::BcfMergeChoice> choices;
  for (const auto& conflict : preview.conflicts) {
    choices.push_back({conflict.key, bcf::BcfMergeSide::Left});
  }
  const auto resolved = bcf::MergeBcfArchiveEntries(*left, *right, choices);
  EXPECT_FALSE(resolved.unresolved.empty());
  EXPECT_TRUE(resolved.files.empty());
  const auto blocked = directory / "blocked-output.bcfzip";
  EXPECT_FALSE(bcf::SaveMergedBcfArchive(resolved.files, blocked, &error));
  EXPECT_FALSE(std::filesystem::exists(blocked));
}

TEST_F(BcfProjectArchiveTest, RoundTripsTopicLocalViewpointsSnapshotsAndComments) {
  const auto input = directory / "input.bcfzip";
  const auto output = directory / "output.bcfzip";
  const auto fixture = makeProjectArchiveFixture();
  ASSERT_TRUE(writeArchiveFixture(input, fixture));

  std::string error;
  const auto imported = bcf::LoadBcfProjectArchive(input, &error);
  ASSERT_TRUE(imported) << error;
  ASSERT_NO_FATAL_FAILURE(expectProjectTopics(*imported));
  EXPECT_FALSE(bcf::LoadBcfArchive(input));

  ASSERT_TRUE(bcf::SaveBcfProjectArchive(*imported, output, &error)) << error;
  const auto names = archiveEntryNames(output);
  for (const auto& entry : fixture) {
    EXPECT_NE(std::ranges::find(names, entry.name), names.end()) << entry.name;
  }
  const auto roundTrip = bcf::LoadBcfProjectArchive(output, &error);
  ASSERT_TRUE(roundTrip) << error;
  expectProjectTopics(*roundTrip);
}

TEST_F(BcfProjectArchiveTest, ExportsSelectedTopicAndPreservesSingleTopicCompatibility) {
  const auto input = directory / "input.bcfzip";
  const auto selectedOutput = directory / "selected.bcfzip";
  const auto legacyOutput = directory / "legacy.bcfzip";
  const auto fixture = makeProjectArchiveFixture();
  ASSERT_TRUE(writeArchiveFixture(input, fixture));
  std::string error;
  const auto imported = bcf::LoadBcfProjectArchive(input, &error);
  ASSERT_TRUE(imported) << error;
  ASSERT_EQ(imported->size(), kProjectTopics.size());

  const auto& expected = kProjectTopics.back();
  const auto selected = std::ranges::find_if(*imported, [&](const auto& topic) {
    return topic.markup.topic.guid == expected.guid;
  });
  ASSERT_NE(selected, imported->end());
  const std::array<const bcf::BcfTopicFolder*, 1> selectedTopics{&*selected};
  ASSERT_TRUE(bcf::SaveBcfProjectArchive(selectedTopics, selectedOutput, &error)) << error;
  const auto loaded = bcf::LoadBcfProjectArchive(selectedOutput, &error);
  ASSERT_TRUE(loaded) << error;
  ASSERT_EQ(loaded->size(), 1u);
  expectProjectTopic(loaded->front(), expected);
  const auto legacyLoaded = bcf::LoadBcfArchive(selectedOutput);
  ASSERT_TRUE(legacyLoaded);
  EXPECT_EQ(legacyLoaded->markup.topic.guid, expected.guid);
  ASSERT_EQ(legacyLoaded->viewpoints.size(), 1u);
  ASSERT_TRUE(legacyLoaded->viewpoints.front().snapshot);
  EXPECT_EQ(legacyLoaded->viewpoints.front().snapshot->selectedBimGuid, expected.componentGuid);

  ASSERT_TRUE(bcf::SaveBcfArchive(*selected, legacyOutput));
  const auto fromLegacy = bcf::LoadBcfProjectArchive(legacyOutput, &error);
  ASSERT_TRUE(fromLegacy) << error;
  ASSERT_EQ(fromLegacy->size(), 1u);
  expectProjectTopic(fromLegacy->front(), expected);
}

TEST_F(BcfProjectArchiveTest, RejectsIncompleteOrMalformedTopicsWithoutPartialImport) {
  struct Defect {
    std::string_view file;
    std::string_view malformedContents;
    bool truncate{false};
  };
  const std::array defects{
      Defect{"markup.bcf", "<Broken>"},
      Defect{"review.bcfv", "<VisualizationInfo>no camera</VisualizationInfo>"},
      Defect{"review.bcfv", "</VisualizationInfo>", true},
      Defect{"review.bcfv", {}},
      Defect{"preview.png", {}},
  };
  const auto validPath = directory / "complete.bcfzip";
  const auto invalidPath = directory / "incomplete.bcfzip";
  const auto fixture = makeProjectArchiveFixture();
  ASSERT_TRUE(writeArchiveFixture(validPath, fixture));
  std::string error;
  const auto existing = bcf::LoadBcfProjectArchive(validPath, &error);
  ASSERT_TRUE(existing) << error;
  ASSERT_EQ(existing->size(), kProjectTopics.size());

  const auto& broken = kProjectTopics.back();
  for (const auto& defect : defects) {
    SCOPED_TRACE(defect.file);
    auto damaged = fixture;
    const auto entry = std::ranges::find(damaged, projectFile(broken, defect.file),
                                         &ArchiveFixtureFile::name);
    ASSERT_NE(entry, damaged.end());
    if (defect.truncate) {
      const auto offset = entry->bytes.rfind(defect.malformedContents);
      ASSERT_NE(offset, std::string::npos);
      entry->bytes.erase(offset);
    } else if (defect.malformedContents.empty()) {
      damaged.erase(entry);
    } else {
      entry->bytes = defect.malformedContents;
    }
    ASSERT_TRUE(writeArchiveFixture(invalidPath, damaged));
    error.clear();
    EXPECT_FALSE(bcf::LoadBcfProjectArchive(invalidPath, &error));
    EXPECT_NE(error.find(broken.guid), std::string::npos) << error;
    EXPECT_NE(error.find(defect.file), std::string::npos) << error;
    ASSERT_NO_FATAL_FAILURE(expectProjectTopics(*existing));
  }
}

TEST_F(BcfProjectArchiveTest, RejectsDuplicateProjectTopicWithoutReplacingExport) {
  const auto input = directory / "input.bcfzip";
  const auto output = directory / "output.bcfzip";
  const auto fixture = makeProjectArchiveFixture();
  ASSERT_TRUE(writeArchiveFixture(input, fixture));
  std::string error;
  const auto imported = bcf::LoadBcfProjectArchive(input, &error);
  ASSERT_TRUE(imported) << error;
  ASSERT_EQ(imported->size(), 2u);
  ASSERT_TRUE(bcf::SaveBcfProjectArchive(*imported, output, &error)) << error;

  const auto readOutput = [&]() {
    std::ifstream file(output, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  };
  const auto originalBytes = readOutput();
  ASSERT_FALSE(originalBytes.empty());
  const auto& first = imported->front();
  const std::array<const bcf::BcfTopicFolder*, 2> duplicateTopics{&first, &first};
  EXPECT_FALSE(bcf::SaveBcfProjectArchive(duplicateTopics, output, &error));
  EXPECT_NE(error.find(first.markup.topic.guid), std::string::npos) << error;
  EXPECT_EQ(readOutput(), originalBytes);
}

TEST(BimMeasurementCapture, AppliesConfiguredSnapModeToSelectedBounds) {
  container::ui::BimInspectionState inspection{};
  inspection.hasSelection = true;
  inspection.hasSelectionBounds = true;
  inspection.selectedObjectIndex = 42u;
  inspection.modelPath = "model.ifc";
  inspection.type = "IfcWall";
  inspection.guid = "wall-guid";
  inspection.selectionBoundsMin = {0.0f, 10.0f, 20.0f};
  inspection.selectionBoundsMax = {4.0f, 16.0f, 28.0f};
  inspection.selectionBoundsCenter = {2.0f, 13.0f, 24.0f};
  inspection.selectionFloorElevation = 9.5f;

  container::ui::BimMeasurementSnapUiState snap{};
  snap.maxScreenDistancePixels = 12.0f;

  snap.mode = container::ui::BimMeasurementSnapMode::Off;
  auto captured =
      container::ui::CaptureBimMeasurementPointFromSelection(inspection, snap);
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->snapKind, container::renderer::BimSnapKind::BoundsCenter);
  EXPECT_EQ(captured->center, inspection.selectionBoundsCenter);

  snap.mode = container::ui::BimMeasurementSnapMode::Vertex;
  captured =
      container::ui::CaptureBimMeasurementPointFromSelection(inspection, snap);
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->snapKind, container::renderer::BimSnapKind::BoundsCorner);
  EXPECT_EQ(captured->center, glm::vec3(0.0f, 10.0f, 20.0f));

  snap.mode = container::ui::BimMeasurementSnapMode::Bounds;
  captured =
      container::ui::CaptureBimMeasurementPointFromSelection(inspection, snap);
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->snapKind, container::renderer::BimSnapKind::BoundsCorner);
  EXPECT_EQ(captured->center, glm::vec3(0.0f, 10.0f, 20.0f));

  snap.mode = container::ui::BimMeasurementSnapMode::Edge;
  captured =
      container::ui::CaptureBimMeasurementPointFromSelection(inspection, snap);
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->snapKind, container::renderer::BimSnapKind::EdgeMidpoint);
  EXPECT_EQ(captured->center, glm::vec3(2.0f, 10.0f, 20.0f));

  snap.mode = container::ui::BimMeasurementSnapMode::Face;
  captured =
      container::ui::CaptureBimMeasurementPointFromSelection(inspection, snap);
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->snapKind, container::renderer::BimSnapKind::FaceCenter);
  EXPECT_EQ(captured->center, glm::vec3(0.0f, 13.0f, 24.0f));

  snap.mode = container::ui::BimMeasurementSnapMode::Floor;
  captured =
      container::ui::CaptureBimMeasurementPointFromSelection(inspection, snap);
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->snapKind, container::renderer::BimSnapKind::FloorElevation);
  EXPECT_EQ(captured->center, glm::vec3(2.0f, 9.5f, 24.0f));
}

TEST_F(BcfProjectArchiveTest, RoundTripsContainerSnapshotFields) {
  auto snapshot = sampleSnapshot();
  snapshot.selectedBimGuid = "2n1$example00000000000";
  snapshot.additionalBimSelections.push_back({"second-guid", "#456"});
  const std::string xml =
      container::ui::bcf::ExportVisualizationInfo(snapshot);

  EXPECT_NE(xml.find("<VisualizationInfo Guid="), std::string::npos);
  EXPECT_NE(xml.find("<PerspectiveCamera>"), std::string::npos);
  EXPECT_NE(xml.find("IfcGuid=\"" + snapshot.selectedBimGuid + "\""), std::string::npos);
  EXPECT_EQ(xml.find("ContainerSnapshot"), std::string::npos);

  const auto path = directory / "review.bcfv";
  ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
  const auto imported = bcf::LoadVisualizationInfo(path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_FALSE(imported->cameraBasis);
  EXPECT_FALSE(imported->projection);
  EXPECT_EQ(imported->label, snapshot.label);
  EXPECT_FLOAT_EQ(imported->camera.position.x, snapshot.camera.position.x);
  EXPECT_FLOAT_EQ(imported->camera.position.y, snapshot.camera.position.y);
  EXPECT_FLOAT_EQ(imported->camera.position.z, snapshot.camera.position.z);
  EXPECT_FLOAT_EQ(imported->camera.rotationDegrees.x,
                  snapshot.camera.rotationDegrees.x);
  EXPECT_FLOAT_EQ(imported->camera.rotationDegrees.y,
                  snapshot.camera.rotationDegrees.y);
  EXPECT_EQ(imported->selectedMeshNode, snapshot.selectedMeshNode);
  EXPECT_EQ(imported->selectedBimObjectIndex,
            snapshot.selectedBimObjectIndex);
  EXPECT_EQ(imported->selectedBimGuid, snapshot.selectedBimGuid);
  EXPECT_EQ(imported->selectedBimType, snapshot.selectedBimType);
  EXPECT_EQ(imported->selectedBimSourceId, snapshot.selectedBimSourceId);
  ASSERT_EQ(imported->additionalBimSelections.size(), 1u);
  EXPECT_EQ(imported->additionalBimSelections.front().guid, "second-guid");
  EXPECT_EQ(imported->additionalBimSelections.front().sourceId, "#456");
  EXPECT_EQ(imported->bimModelPath, snapshot.bimModelPath);
  EXPECT_TRUE(imported->bimFilter.typeFilterEnabled);
  EXPECT_EQ(imported->bimFilter.type, "IfcDoor");
  EXPECT_TRUE(imported->bimFilter.storeyFilterEnabled);
  EXPECT_EQ(imported->bimFilter.storey, "Level 01");
  EXPECT_TRUE(imported->bimFilter.storeyId.empty());
  EXPECT_TRUE(imported->bimFilter.statusFilterEnabled);
  EXPECT_EQ(imported->bimFilter.status, "Existing");
  EXPECT_TRUE(imported->bimFilter.isolateSelection);
  EXPECT_EQ(imported->bimFilter.disciplinePreset,
            container::renderer::BimDisciplinePreset::MepXray);
  EXPECT_TRUE(imported->phaseTimeline.enabled);
  EXPECT_EQ(imported->phaseTimeline.activePhaseIndex, 2u);
  EXPECT_TRUE(imported->phaseTimeline.showExisting);
  EXPECT_FALSE(imported->phaseTimeline.showNew);
  EXPECT_TRUE(imported->phaseTimeline.showDemolished);
  EXPECT_TRUE(imported->phaseTimeline.ghostFuture);
}

TEST_F(BcfProjectArchiveTest, RoundTripsExactStoreyFilterIdentity) {
  auto snapshot = sampleSnapshot();
  snapshot.bimFilter.storeyId = "ifc:9:structure#14";
  const auto path = directory / "storey-identity.bcfv";
  ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));

  const auto imported = bcf::LoadVisualizationInfo(path);
  ASSERT_TRUE(imported);
  EXPECT_TRUE(imported->bimFilter.storeyFilterEnabled);
  EXPECT_EQ(imported->bimFilter.storey, "Level 01");
  EXPECT_EQ(imported->bimFilter.storeyId, snapshot.bimFilter.storeyId);
}

TEST_F(BcfProjectArchiveTest, RoundTripsOptionalServiceRoutesWithoutChangingStandardBcf) {
  using container::renderer::BimServiceRouteOverlaySettings;
  using container::renderer::BimServiceRouteProjection;
  const std::array settings{
      BimServiceRouteOverlaySettings{false, false, false, BimServiceRouteProjection::SourceElevation},
      BimServiceRouteOverlaySettings{true, true, false, BimServiceRouteProjection::ProjectedPlan},
      BimServiceRouteOverlaySettings{true, false, true, BimServiceRouteProjection::SourceElevation},
      BimServiceRouteOverlaySettings{false, true, true, BimServiceRouteProjection::ProjectedPlan}};
  constexpr std::array<std::string_view, 4> expectedTags{
      R"xml(<ServiceRoutes Enabled="false" Plumbing="false" Electrical="false" Projection="source-elevation"/>)xml",
      R"xml(<ServiceRoutes Enabled="true" Plumbing="true" Electrical="false" Projection="projected-plan"/>)xml",
      R"xml(<ServiceRoutes Enabled="true" Plumbing="false" Electrical="true" Projection="source-elevation"/>)xml",
      R"xml(<ServiceRoutes Enabled="false" Plumbing="true" Electrical="true" Projection="projected-plan"/>)xml"};
  auto snapshot = sampleSnapshot();
  snapshot.presentation.emplace();
  const auto standardWithoutRoutes = bcf::ExportVisualizationInfo(snapshot);
  ASSERT_FALSE(standardWithoutRoutes.empty());
  const auto nativeWithoutRoutes = bcf::ExportNativeViewpoint(snapshot);
  EXPECT_EQ(nativeWithoutRoutes.find("ServiceRoutes"), std::string::npos);
  const auto legacy = bcf::ImportVisualizationInfo(nativeWithoutRoutes);
  ASSERT_TRUE(legacy);
  ASSERT_TRUE(legacy->presentation);
  EXPECT_FALSE(legacy->presentation->serviceRoutes);

  const auto path = directory / "service-routes.bcfv";
  for (size_t i = 0; i < settings.size(); ++i) {
    SCOPED_TRACE(i);
    snapshot.presentation->serviceRoutes = settings[i];
    const auto xml = bcf::ExportNativeViewpoint(snapshot);
    EXPECT_NE(xml.find(expectedTags[i]), std::string::npos);
    EXPECT_EQ(bcf::ExportVisualizationInfo(snapshot), standardWithoutRoutes);
    const auto standard = bcf::ImportVisualizationInfo(bcf::ExportVisualizationInfo(snapshot));
    ASSERT_TRUE(standard);
    EXPECT_FALSE(standard->presentation);

    ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
    const auto paired = bcf::LoadVisualizationInfo(path);
    const auto native = bcf::ImportVisualizationInfo(xml);
    for (const auto* restored : {&paired, &native}) {
      ASSERT_TRUE(*restored);
      ASSERT_TRUE((*restored)->presentation);
      ASSERT_TRUE((*restored)->presentation->serviceRoutes);
      EXPECT_EQ(*(*restored)->presentation->serviceRoutes, settings[i]);
    }
  }
}

TEST(BcfViewpoint, LegacyNativePresentationDoesNotSupplyServiceRoutes) {
  const auto imported = bcf::ImportVisualizationInfo(R"xml(
<VisualizationInfo>
  <ContainerSnapshot>
    <Camera PositionX="1" PositionY="2" PositionZ="3"/>
    <ViewpointPresentation>
      <FloorPlan Enabled="true" SourceElevation="true"/>
    </ViewpointPresentation>
  </ContainerSnapshot>
</VisualizationInfo>)xml");
  ASSERT_TRUE(imported);
  ASSERT_TRUE(imported->presentation);
  EXPECT_TRUE(imported->presentation->floorPlan.enabled);
  EXPECT_EQ(imported->presentation->floorPlan.elevationMode,
            container::ui::BimFloorPlanElevationMode::SourceElevation);
  EXPECT_FALSE(imported->presentation->serviceRoutes);
}

TEST_F(BcfProjectArchiveTest, RejectsInvalidServiceRouteProjectionWithoutOverridingStandardBcf) {
  auto snapshot = sampleSnapshot();
  snapshot.presentation.emplace();
  snapshot.presentation->serviceRoutes = container::renderer::BimServiceRouteOverlaySettings{
      true, false, true, container::renderer::BimServiceRouteProjection::ProjectedPlan};
  const auto path = directory / "invalid-service-routes.bcfv";
  const auto companionPath = std::filesystem::path(path.string() + ".container.xml");
  constexpr std::string_view validProjection = " Projection=\"projected-plan\"";
  for (const std::string_view projection : {
           "", " Projection=\"\"", " Projection=\"projected-ground\"",
           " Projection=\"ProjectedPlan\""}) {
    SCOPED_TRACE(projection);
    const auto xml = std::format(R"xml(
<VisualizationInfo>
  <ContainerSnapshot>
    <Camera PositionX="10"/>
    <ViewpointPresentation>
      <ServiceRoutes Enabled="true" Plumbing="false" Electrical="true"{}/>
    </ViewpointPresentation>
  </ContainerSnapshot>
</VisualizationInfo>)xml", projection);
    EXPECT_FALSE(bcf::ImportVisualizationInfo(xml));

    ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
    std::string companion;
    {
      std::ifstream input(companionPath, std::ios::binary);
      ASSERT_TRUE(input);
      companion.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    const auto attribute = companion.find(validProjection);
    ASSERT_NE(attribute, std::string::npos);
    companion.replace(attribute, validProjection.size(), projection);
    {
      std::ofstream output(companionPath, std::ios::binary);
      output << companion;
      ASSERT_TRUE(output);
    }
    const auto restored = bcf::LoadVisualizationInfo(path);
    ASSERT_TRUE(restored);
    EXPECT_TRUE(restored->standardMetricCoordinates);
    EXPECT_EQ(restored->camera.position, snapshot.camera.position);
    EXPECT_FALSE(restored->presentation);
  }
}

TEST_F(BcfProjectArchiveTest, RoundTripsBimFilterDisciplinePresetValues) {
  using container::renderer::BimDisciplinePreset;

  const std::array presets{
      BimDisciplinePreset::None,
      BimDisciplinePreset::Architecture,
      BimDisciplinePreset::MepXray,
  };

  for (const BimDisciplinePreset preset : presets) {
    SCOPED_TRACE(static_cast<uint32_t>(preset));
    auto snapshot = sampleSnapshot();
    snapshot.bimFilter.disciplinePreset = preset;

    const auto path = directory / "discipline.bcfv";
    ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
    const auto imported = bcf::LoadVisualizationInfo(path);

    ASSERT_TRUE(imported.has_value());
    EXPECT_EQ(imported->bimFilter.disciplinePreset, preset);
  }
}

TEST(BcfViewpoint, SavesAndLoadsVisualizationInfoFile) {
  const auto snapshot = sampleSnapshot();
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "container_bcf_viewpoint.bcfv";

  ASSERT_TRUE(container::ui::bcf::SaveVisualizationInfo(snapshot, path));
  const auto imported = container::ui::bcf::LoadVisualizationInfo(path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(imported->label, snapshot.label);
  EXPECT_EQ(imported->selectedBimGuid, snapshot.selectedBimGuid);

  std::error_code ec;
  std::filesystem::remove(path, ec);
  std::filesystem::remove(path.string() + ".container.xml", ec);
}

TEST(BcfViewpoint, SavesAndLoadsStandaloneVisualizationInfoWithMarkup) {
  namespace bcf = container::ui::bcf;
  const auto snapshot = sampleSnapshot();
  const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                     "container_bcf_viewpoint_with_markup.bcfv";
  const bcf::BcfViewpointMarkup markup{
      .guid = "standalone-viewpoint-guid",
      .viewpointFile = "review.bcfv",
      .snapshotFile = "door-review.png",
      .pins = {{.guid = "located-pin-guid",
                .label = "Door & frame",
                .hasLocation = true,
                .location = {4.0f, -5.0f, 6.25f},
                .ifcGuid = snapshot.selectedBimGuid,
                .sourceId = snapshot.selectedBimSourceId},
               {.guid = "unlocated-pin-guid",
                .label = "Check hardware",
                .ifcGuid = "3n1$hardware",
                .sourceId = "#43"}},
      .lines = {{
          .guid = "clearance-line-guid",
          .start = {1.0f, 2.0f, 3.0f},
          .end = {4.0f, 5.0f, 6.0f},
          .color = {0.2f, 0.4f, 0.8f},
          .label = "Clearance < 3 m",
      }},
  };

  ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, markup, path));
  const auto legacySnapshot = bcf::LoadVisualizationInfo(path);
  const auto loaded = bcf::LoadVisualizationInfoWithMarkup(path);
  std::error_code ec;
  std::filesystem::remove(path, ec);
  std::filesystem::remove(path.string() + ".container.xml", ec);

  ASSERT_TRUE(legacySnapshot.has_value());
  EXPECT_EQ(legacySnapshot->selectedBimGuid, snapshot.selectedBimGuid);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->snapshot.label, snapshot.label);
  EXPECT_EQ(loaded->snapshot.camera.position, snapshot.camera.position);
  EXPECT_EQ(loaded->snapshot.selectedBimGuid, snapshot.selectedBimGuid);
  EXPECT_EQ(loaded->markup.guid, markup.guid);
  EXPECT_EQ(loaded->markup.viewpointFile, markup.viewpointFile);
  EXPECT_EQ(loaded->markup.snapshotFile, markup.snapshotFile);
  ASSERT_EQ(loaded->markup.pins.size(), 2u);
  const bcf::BcfPin& pin = loaded->markup.pins.front();
  EXPECT_EQ(pin.guid, markup.pins.front().guid);
  EXPECT_EQ(pin.label, markup.pins.front().label);
  EXPECT_TRUE(pin.hasLocation);
  EXPECT_EQ(pin.location, markup.pins.front().location);
  EXPECT_EQ(pin.ifcGuid, snapshot.selectedBimGuid);
  EXPECT_EQ(pin.sourceId, snapshot.selectedBimSourceId);
  EXPECT_EQ(loaded->markup.pins.back().guid, markup.pins.back().guid);
  EXPECT_EQ(loaded->markup.pins.back().label, markup.pins.back().label);
  EXPECT_FALSE(loaded->markup.pins.back().hasLocation);
  ASSERT_EQ(loaded->markup.lines.size(), 1u);
  const bcf::BcfMarkupLine& line = loaded->markup.lines.front();
  EXPECT_EQ(line.guid, markup.lines.front().guid);
  EXPECT_EQ(line.label, markup.lines.front().label);
  EXPECT_EQ(line.start, markup.lines.front().start);
  EXPECT_EQ(line.end, markup.lines.front().end);
  EXPECT_EQ(line.color, markup.lines.front().color);

  const auto issuePins =
      container::renderer::exportBcfPinsAsIssueOverlayMarkers(loaded->markup);
  ASSERT_EQ(issuePins.size(), 1u);
  EXPECT_EQ(issuePins.front().position, pin.location);
  EXPECT_EQ(issuePins.front().label, pin.label);
  EXPECT_EQ(issuePins.front().ifcGuid, pin.ifcGuid);
  EXPECT_EQ(issuePins.front().sourceId, pin.sourceId);
}

TEST(BcfViewpoint, RejectsStandaloneMarkupWithoutViewpoint) {
  namespace bcf = container::ui::bcf;
  const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                     "container_bcf_markup_without_viewpoint.bcfv";
  std::ofstream file(path, std::ios::binary);
  file << R"xml(<VisualizationInfo><ContainerMarkup Guid="orphaned"/>
</VisualizationInfo>)xml";
  file.close();
  ASSERT_TRUE(file);
  EXPECT_FALSE(bcf::LoadVisualizationInfoWithMarkup(path).has_value());

  std::error_code ec;
  std::filesystem::remove(path, ec);
  EXPECT_FALSE(bcf::LoadVisualizationInfoWithMarkup(path).has_value());
  EXPECT_FALSE(
      bcf::LoadVisualizationInfoWithMarkup(path.parent_path()).has_value());
}

TEST(BcfViewpoint, PreservesViewpointWhenMarkupCoordinatesAreOutOfRange) {
  namespace bcf = container::ui::bcf;
  const auto snapshot = sampleSnapshot();
  const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                     "container_bcf_out_of_range_markup.bcfv";
  std::string xml = bcf::ExportVisualizationInfo(snapshot);
  xml.insert(xml.find("</VisualizationInfo>"), R"xml(
  <ContainerMarkup>
    <Pin Label="Unplaced" IfcGuid="2n1$example" AuthoringToolId="#42">
      <Point><X>1e100</X><Y>0</Y><Z>0</Z></Point>
    </Pin>
    <MarkupLine Guid="invalid-endpoint">
      <Start><X>0</X><Y>0</Y><Z>0</Z></Start>
      <End><X>0</X><Y>1e100</Y><Z>0</Z></End>
    </MarkupLine>
  </ContainerMarkup>
)xml");
  std::ofstream file(path, std::ios::binary);
  file << xml;
  file.close();
  ASSERT_TRUE(file);
  const auto loaded = bcf::LoadVisualizationInfoWithMarkup(path);
  std::error_code ec;
  std::filesystem::remove(path, ec);

  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->snapshot.camera.position, snapshot.camera.position);
  ASSERT_EQ(loaded->markup.pins.size(), 1u);
  const bcf::BcfPin& pin = loaded->markup.pins.front();
  EXPECT_EQ(pin.guid, bcf::StablePinGuid("2n1$example", "#42"));
  EXPECT_EQ(pin.label, "Unplaced");
  EXPECT_FALSE(pin.hasLocation);
  EXPECT_TRUE(loaded->markup.lines.empty());
}

TEST(BcfViewpoint, ImportsStandardPerspectiveCameraWithoutContainerSnapshot) {
  constexpr const char* kStandardBcf = R"xml(
<VisualizationInfo Guid="2eef5bf7-652e-48c9-8f78-ee8cefbeb73e">
  <Components>
    <Selection>
      <Component IfcGuid="3abc000000000000000000"><AuthoringToolId>#123</AuthoringToolId></Component>
    </Selection>
  </Components>
  <PerspectiveCamera>
    <CameraViewPoint>
      <X>10</X>
      <Y>5</Y>
      <Z>2</Z>
    </CameraViewPoint>
    <CameraDirection>
      <X>0</X>
      <Y>1</Y>
      <Z>0</Z>
    </CameraDirection>
    <CameraUpVector>
      <X>0</X>
      <Y>0</Y>
      <Z>1</Z>
    </CameraUpVector>
    <FieldOfView>60</FieldOfView>
    <AspectRatio>1.5</AspectRatio>
  </PerspectiveCamera>
</VisualizationInfo>
)xml";

  const auto imported =
      container::ui::bcf::ImportVisualizationInfo(kStandardBcf);
  ASSERT_TRUE(imported.has_value());
  EXPECT_FLOAT_EQ(imported->camera.position.x, 10.0f);
  EXPECT_FLOAT_EQ(imported->camera.position.y, 2.0f);
  EXPECT_FLOAT_EQ(imported->camera.position.z, -5.0f);
  EXPECT_NEAR(imported->camera.rotationDegrees.x, 0.0f, 1.0e-5f);
  EXPECT_NEAR(imported->camera.rotationDegrees.y, 90.0f, 1.0e-5f);
  EXPECT_EQ(imported->selectedBimGuid, "3abc000000000000000000");
  EXPECT_EQ(imported->selectedBimSourceId, "#123");
  EXPECT_TRUE(imported->standardMetricCoordinates);
  EXPECT_FALSE(imported->cameraBasis);
  ASSERT_TRUE(imported->clippingPlanes);
  EXPECT_TRUE(imported->clippingPlanes->empty());

  const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                     "container_bcf_standard_perspective.bcfv";
  std::ofstream file(path, std::ios::binary);
  file << kStandardBcf;
  file.close();
  ASSERT_TRUE(file);
  const auto loaded = container::ui::bcf::LoadVisualizationInfoWithMarkup(path);
  std::error_code ec;
  std::filesystem::remove(path, ec);

  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->snapshot.camera.position, imported->camera.position);
  EXPECT_EQ(loaded->snapshot.selectedBimGuid, imported->selectedBimGuid);
  EXPECT_TRUE(loaded->markup.guid.empty());
  EXPECT_TRUE(loaded->markup.viewpointFile.empty());
  EXPECT_TRUE(loaded->markup.snapshotFile.empty());
  EXPECT_TRUE(loaded->markup.pins.empty());
  EXPECT_TRUE(loaded->markup.lines.empty());
}

TEST(BcfViewpoint, ImportsStandardVerticalCameraBasis) {
  const auto imported = bcf::ImportVisualizationInfo(R"xml(
<VisualizationInfo>
  <OrthogonalCamera>
    <CameraViewPoint><X>10</X><Y>5</Y><Z>2</Z></CameraViewPoint>
    <CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>
    <CameraUpVector><X>3</X><Y>4</Y><Z>0</Z></CameraUpVector>
    <ViewToWorldScale>12.5</ViewToWorldScale>
    <AspectRatio>2.5</AspectRatio>
  </OrthogonalCamera>
</VisualizationInfo>
)xml");
  ASSERT_TRUE(imported);
  ASSERT_TRUE(imported->cameraBasis);
  EXPECT_EQ(imported->cameraBasis->direction, glm::vec3(0, -1, 0));
  EXPECT_EQ(imported->cameraBasis->up, glm::vec3(0.6f, 0, -0.8f));
  ASSERT_TRUE(imported->projection);
  EXPECT_TRUE(imported->projection->orthographic);
  EXPECT_FLOAT_EQ(imported->projection->orthographicViewHeight, 12.5f);
  EXPECT_FLOAT_EQ(imported->projection->aspectRatio, 2.5f);
  EXPECT_FALSE(imported->projection->fixedAspect);
  EXPECT_FALSE(imported->projection->clipRange);
}

TEST_F(BcfProjectArchiveTest, PreservesAuthoredCameraBasisAndNativeClipRanges) {
  using namespace container::ui;
  for (const bool orthographic : {false, true}) {
    SCOPED_TRACE(orthographic);
    auto snapshot = sampleSnapshot();
    snapshot.metresPerRendererUnit = 0.001;
    snapshot.cameraBasis = ViewpointCameraBasis{{0, 0, -1}, {0.6f, 0.8f, 0}};
    snapshot.projection = ViewpointProjectionState{
        .orthographic = orthographic,
        .verticalFieldOfViewDegrees = 37.5f,
        .orthographicViewHeight = 3500.0f,
        .aspectRatio = 2.5f,
        .clipRange = ViewpointClipRange{orthographic ? 0.0f : 0.25f, 1500.0f, !orthographic},
        .fixedAspect = true};
    const auto xml = bcf::ExportVisualizationInfo(snapshot);
    ASSERT_FALSE(xml.empty());
    EXPECT_EQ(xml.find("NearPlane"), std::string::npos);
    EXPECT_EQ(xml.find("FarPlane"), std::string::npos);
    EXPECT_EQ(xml.find("InfiniteFar"), std::string::npos);
    EXPECT_EQ(xml.find("FixedAspect"), std::string::npos);
    const auto standard = bcf::ImportVisualizationInfo(xml);
    ASSERT_TRUE(standard);
    EXPECT_TRUE(standard->standardMetricCoordinates);
    EXPECT_EQ(standard->camera.position, glm::vec3(0.001f, 0.002f, 0.003f));
    ASSERT_TRUE(standard->cameraBasis);
    EXPECT_EQ(standard->cameraBasis->direction, snapshot.cameraBasis->direction);
    EXPECT_EQ(standard->cameraBasis->up, snapshot.cameraBasis->up);
    ASSERT_TRUE(standard->projection);
    EXPECT_EQ(standard->projection->orthographic, orthographic);
    if (orthographic)
      EXPECT_FLOAT_EQ(standard->projection->orthographicViewHeight, 3.5f);
    else
      EXPECT_FLOAT_EQ(standard->projection->verticalFieldOfViewDegrees, 37.5f);
    EXPECT_FLOAT_EQ(standard->projection->aspectRatio, 2.5f);
    EXPECT_FALSE(standard->projection->fixedAspect);
    EXPECT_FALSE(standard->projection->clipRange);

    const auto path = directory / (orthographic ? "ortho.bcfv" : "perspective.bcfv");
    ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
    const auto paired = bcf::LoadVisualizationInfo(path);
    const auto native = bcf::ImportVisualizationInfo(bcf::ExportNativeViewpoint(snapshot));
    for (const auto* restored : {&paired, &native}) {
      ASSERT_TRUE(*restored);
      EXPECT_FALSE((*restored)->standardMetricCoordinates);
      EXPECT_DOUBLE_EQ((*restored)->metresPerRendererUnit, snapshot.metresPerRendererUnit);
      EXPECT_EQ((*restored)->camera.position, snapshot.camera.position);
      ASSERT_TRUE((*restored)->cameraBasis);
      EXPECT_EQ((*restored)->cameraBasis->direction, snapshot.cameraBasis->direction);
      EXPECT_EQ((*restored)->cameraBasis->up, snapshot.cameraBasis->up);
      ASSERT_TRUE((*restored)->projection);
      EXPECT_EQ((*restored)->projection->orthographic, orthographic);
      EXPECT_FLOAT_EQ((*restored)->projection->orthographicViewHeight, 3500.0f);
      EXPECT_FLOAT_EQ((*restored)->projection->aspectRatio, 2.5f);
      EXPECT_TRUE((*restored)->projection->fixedAspect);
      ASSERT_TRUE((*restored)->projection->clipRange);
      EXPECT_FLOAT_EQ((*restored)->projection->clipRange->nearPlane, orthographic ? 0.0f : 0.25f);
      EXPECT_FLOAT_EQ((*restored)->projection->clipRange->farPlane, 1500.0f);
      EXPECT_EQ((*restored)->projection->clipRange->infiniteFar, !orthographic);
    }
  }
}

TEST(BcfViewpoint, RoundTripsTopicCommentsAndViewpointPins) {
  container::ui::bcf::BcfMarkup markup{};
  markup.topic.guid = "topic-1";
  markup.topic.title = "Door clearance";
  markup.topic.status = "Open";
  markup.topic.priority = "High";
  markup.topic.labels = {"coordination", "door"};
  markup.topic.tags = {"egress", "clearance"};

  container::ui::bcf::BcfViewpointMarkup viewpoint{};
  viewpoint.guid = "viewpoint-1";
  viewpoint.viewpointFile = "viewpoint.bcfv";
  viewpoint.snapshotFile = "snapshot.png";
  viewpoint.pins.push_back({
      .label = "Door leaf",
      .hasLocation = true,
      .location = {1.0f, 2.0f, 3.0f},
      .ifcGuid = "2n1$example",
      .sourceId = "#42",
  });
  markup.viewpoints.push_back(viewpoint);

  container::ui::bcf::BcfViewpointMarkup secondViewpoint{};
  secondViewpoint.guid = "viewpoint-2";
  secondViewpoint.viewpointFile = "viewpoint-2.bcfv";
  secondViewpoint.pins.push_back({
      .label = "Frame",
      .hasLocation = true,
      .location = {2.0f, 3.0f, 4.0f},
      .ifcGuid = "3n1$frame",
      .sourceId = "#43",
  });
  markup.viewpoints.push_back(secondViewpoint);

  markup.comments.push_back({
      .guid = "comment-1",
      .date = "2026-05-03T12:00:00Z",
      .author = "Reviewer",
      .text = "Please verify the clear opening.",
      .viewpointGuid = "viewpoint-1",
  });
  markup.comments.push_back({
      .guid = "comment-2",
      .author = "Architect",
      .text = "Frame detail is the second viewpoint.",
      .viewpointGuid = "viewpoint-2",
  });

  const std::string xml = container::ui::bcf::ExportMarkup(markup);
  EXPECT_NE(xml.find("<Markup>"), std::string::npos);
  EXPECT_NE(xml.find("TopicStatus=\"Open\""), std::string::npos);
  EXPECT_NE(xml.find("IfcGuid=\"2n1$example\""), std::string::npos);
  EXPECT_NE(xml.find("<Label>coordination</Label>"), std::string::npos);
  EXPECT_NE(xml.find("<Tag>egress</Tag>"), std::string::npos);
  const std::string expectedPinGuid =
      container::ui::bcf::StablePinGuid("2n1$example", "#42", "topic-1");
  EXPECT_NE(xml.find("Guid=\"" + expectedPinGuid + "\""), std::string::npos);

  const auto imported = container::ui::bcf::ImportMarkup(xml);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(imported->topic.guid, "topic-1");
  EXPECT_EQ(imported->topic.title, "Door clearance");
  EXPECT_EQ(imported->topic.status, "Open");
  EXPECT_EQ(imported->topic.priority, "High");
  ASSERT_EQ(imported->topic.labels.size(), 2u);
  EXPECT_EQ(imported->topic.labels.front(), "coordination");
  ASSERT_EQ(imported->topic.tags.size(), 2u);
  EXPECT_EQ(imported->topic.tags.front(), "egress");

  ASSERT_EQ(imported->comments.size(), 2u);
  EXPECT_EQ(imported->comments.front().guid, "comment-1");
  EXPECT_EQ(imported->comments.front().author, "Reviewer");
  EXPECT_EQ(imported->comments.front().text,
            "Please verify the clear opening.");
  EXPECT_EQ(imported->comments.front().viewpointGuid, "viewpoint-1");
  EXPECT_EQ(imported->comments.back().viewpointGuid, "viewpoint-2");

  ASSERT_EQ(imported->viewpoints.size(), 2u);
  EXPECT_EQ(imported->viewpoints.front().guid, "viewpoint-1");
  ASSERT_EQ(imported->viewpoints.front().pins.size(), 1u);
  const container::ui::bcf::BcfPin& pin =
      imported->viewpoints.front().pins.front();
  EXPECT_EQ(pin.guid, expectedPinGuid);
  EXPECT_EQ(pin.label, "Door leaf");
  EXPECT_TRUE(pin.hasLocation);
  EXPECT_FLOAT_EQ(pin.location.x, 1.0f);
  EXPECT_FLOAT_EQ(pin.location.y, 2.0f);
  EXPECT_FLOAT_EQ(pin.location.z, 3.0f);
  EXPECT_EQ(pin.ifcGuid, "2n1$example");
  EXPECT_EQ(pin.sourceId, "#42");
  ASSERT_EQ(imported->viewpoints.back().pins.size(), 1u);
  EXPECT_EQ(imported->viewpoints.back().pins.front().guid,
            container::ui::bcf::StablePinGuid("3n1$frame", "#43", "topic-1"));
}

TEST_F(BcfProjectArchiveTest, VisualizationInfoPinsDoNotBreakSnapshotImport) {
  const auto snapshot = sampleSnapshot();
  container::ui::bcf::BcfViewpointMarkup markup{};
  markup.guid = "viewpoint-1";
  markup.pins.push_back({
      .guid = "pin-1",
      .label = "Selected door",
      .hasLocation = true,
      .location = {4.0f, 5.0f, 6.0f},
      .ifcGuid = snapshot.selectedBimGuid,
      .sourceId = snapshot.selectedBimSourceId,
  });

  const auto path = directory / "with-pins.bcfv";
  ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, markup, path));
  const auto importedSnapshot = bcf::LoadVisualizationInfo(path);
  ASSERT_TRUE(importedSnapshot.has_value());
  EXPECT_EQ(importedSnapshot->label, snapshot.label);
  EXPECT_EQ(importedSnapshot->selectedBimGuid, snapshot.selectedBimGuid);
  EXPECT_EQ(importedSnapshot->selectedBimSourceId,
            snapshot.selectedBimSourceId);

  const auto imported = bcf::LoadVisualizationInfoWithMarkup(path);
  ASSERT_TRUE(imported.has_value());
  EXPECT_EQ(imported->markup.guid, "viewpoint-1");
  ASSERT_EQ(imported->markup.pins.size(), 1u);
  EXPECT_TRUE(imported->markup.pins.front().hasLocation);
  EXPECT_EQ(imported->markup.pins.front().ifcGuid, snapshot.selectedBimGuid);
  EXPECT_EQ(imported->markup.pins.front().sourceId,
            snapshot.selectedBimSourceId);
  EXPECT_FLOAT_EQ(imported->markup.pins.front().location.x, 4.0f);
}

TEST(BcfViewpoint, SavesAndLoadsUnpackedTopicFolder) {
  const auto snapshot = sampleSnapshot();
  auto secondSnapshot = snapshot;
  secondSnapshot.label = "Frame review";
  secondSnapshot.selectedBimGuid = "3n1$frame";
  secondSnapshot.selectedBimSourceId = "#43";
  secondSnapshot.camera.position = {7.0f, 8.0f, 9.0f};

  container::ui::bcf::BcfTopicFolder folder{};
  folder.markup.topic.guid = "topic-folder";
  folder.markup.topic.title = "Door and frame";
  folder.markup.topic.status = "Open";
  folder.markup.topic.labels = {"coordination"};

  container::ui::bcf::BcfTopicViewpoint first{};
  first.markup.guid = "viewpoint-a";
  first.markup.viewpointFile = "viewpoint-a.bcfv";
  first.markup.pins.push_back({
      .label = "Door",
      .hasLocation = true,
      .location = {1.0f, 2.0f, 3.0f},
      .ifcGuid = snapshot.selectedBimGuid,
      .sourceId = snapshot.selectedBimSourceId,
  });
  first.snapshot = snapshot;
  folder.viewpoints.push_back(first);

  container::ui::bcf::BcfTopicViewpoint second{};
  second.markup.guid = "viewpoint-b";
  second.markup.viewpointFile = "viewpoint-b.bcfv";
  second.markup.pins.push_back({
      .label = "Frame",
      .hasLocation = true,
      .location = {7.0f, 8.0f, 9.0f},
      .ifcGuid = secondSnapshot.selectedBimGuid,
      .sourceId = secondSnapshot.selectedBimSourceId,
  });
  second.snapshot = secondSnapshot;
  folder.viewpoints.push_back(second);

  folder.markup.comments.push_back({
      .guid = "comment-a",
      .author = "Reviewer",
      .text = "Door issue",
      .viewpointGuid = "viewpoint-a",
  });
  folder.markup.comments.push_back({
      .guid = "comment-b",
      .author = "Reviewer",
      .text = "Frame issue",
      .viewpointGuid = "viewpoint-b",
  });

  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "container_bcf_topic_folder";
  std::error_code ec;
  std::filesystem::remove_all(path, ec);

  ASSERT_TRUE(container::ui::bcf::SaveTopicFolder(folder, path));
  EXPECT_TRUE(std::filesystem::exists(path / "markup.bcf"));
  EXPECT_TRUE(std::filesystem::exists(path / "viewpoint-a.bcfv"));
  EXPECT_TRUE(std::filesystem::exists(path / "viewpoint-b.bcfv"));

  const auto loaded = container::ui::bcf::LoadTopicFolder(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->markup.topic.title, "Door and frame");
  ASSERT_EQ(loaded->markup.topic.labels.size(), 1u);
  EXPECT_EQ(loaded->markup.topic.labels.front(), "coordination");
  ASSERT_EQ(loaded->markup.comments.size(), 2u);
  EXPECT_EQ(loaded->markup.comments.front().viewpointGuid, "viewpoint-a");
  EXPECT_EQ(loaded->markup.comments.back().viewpointGuid, "viewpoint-b");

  ASSERT_EQ(loaded->viewpoints.size(), 2u);
  ASSERT_TRUE(loaded->viewpoints.front().snapshot.has_value());
  EXPECT_EQ(loaded->viewpoints.front().snapshot->selectedBimGuid,
            snapshot.selectedBimGuid);
  ASSERT_TRUE(loaded->viewpoints.back().snapshot.has_value());
  EXPECT_EQ(loaded->viewpoints.back().snapshot->selectedBimGuid,
            secondSnapshot.selectedBimGuid);
  ASSERT_EQ(loaded->viewpoints.front().markup.pins.size(), 1u);
  EXPECT_EQ(loaded->viewpoints.front().markup.pins.front().guid,
            container::ui::bcf::StablePinGuid(
                snapshot.selectedBimGuid, snapshot.selectedBimSourceId,
                "topic-folder"));

  std::filesystem::remove_all(path, ec);
}

TEST(BcfViewpoint, TopicFolderImportCompletesVisualizationPinGuidWithTopic) {
  const auto snapshot = sampleSnapshot();

  const std::filesystem::path firstPath =
      std::filesystem::temp_directory_path() / "container_bcf_topic_a";
  const std::filesystem::path secondPath =
      std::filesystem::temp_directory_path() / "container_bcf_topic_b";
  std::error_code ec;
  std::filesystem::remove_all(firstPath, ec);
  std::filesystem::remove_all(secondPath, ec);
  std::filesystem::create_directories(firstPath, ec);
  std::filesystem::create_directories(secondPath, ec);

  const auto writeTopic = [&snapshot](const std::filesystem::path& path,
                                      std::string_view topicGuid) {
    std::ofstream markup(path / "markup.bcf", std::ios::binary);
    markup << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<Markup>\n"
              "  <Topic Guid=\""
           << topicGuid
           << "\">\n"
              "    <Title>Imported topic</Title>\n"
              "  </Topic>\n"
              "  <Viewpoints>\n"
              "    <ViewPoint Guid=\"viewpoint-a\" Viewpoint=\"viewpoint.bcfv\"/>\n"
              "  </Viewpoints>\n"
              "</Markup>\n";

    std::ofstream viewpoint(path / "viewpoint.bcfv", std::ios::binary);
    viewpoint << "<VisualizationInfo>\n"
                 "  <PerspectiveCamera>\n"
                 "    <CameraViewPoint><X>1</X><Y>2</Y><Z>3</Z></CameraViewPoint>\n"
                 "    <CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>\n"
                 "    <CameraUpVector><X>0</X><Y>1</Y><Z>0</Z></CameraUpVector>\n"
                 "  </PerspectiveCamera>\n"
                 "  <ContainerMarkup Guid=\"viewpoint-a\">\n"
                 "    <Pin Label=\"Door pin\" IfcGuid=\""
              << snapshot.selectedBimGuid << "\" AuthoringToolId=\""
              << snapshot.selectedBimSourceId
              << "\">\n"
                 "      <Location><X>1</X><Y>2</Y><Z>3</Z></Location>\n"
                 "    </Pin>\n"
                 "  </ContainerMarkup>\n"
                 "</VisualizationInfo>\n";
  };

  writeTopic(firstPath, "topic-folder-a");
  writeTopic(secondPath, "topic-folder-b");

  const auto loadedFirst = container::ui::bcf::LoadTopicFolder(firstPath);
  const auto loadedSecond = container::ui::bcf::LoadTopicFolder(secondPath);
  ASSERT_TRUE(loadedFirst.has_value());
  ASSERT_TRUE(loadedSecond.has_value());
  ASSERT_EQ(loadedFirst->viewpoints.size(), 1u);
  ASSERT_EQ(loadedSecond->viewpoints.size(), 1u);
  ASSERT_EQ(loadedFirst->viewpoints.front().markup.pins.size(), 1u);
  ASSERT_EQ(loadedSecond->viewpoints.front().markup.pins.size(), 1u);

  const std::string firstGuid =
      loadedFirst->viewpoints.front().markup.pins.front().guid;
  const std::string secondGuid =
      loadedSecond->viewpoints.front().markup.pins.front().guid;
  EXPECT_EQ(firstGuid,
            container::ui::bcf::StablePinGuid(
                snapshot.selectedBimGuid, snapshot.selectedBimSourceId,
                "topic-folder-a"));
  EXPECT_EQ(secondGuid,
            container::ui::bcf::StablePinGuid(
                snapshot.selectedBimGuid, snapshot.selectedBimSourceId,
                "topic-folder-b"));
  EXPECT_NE(firstGuid, secondGuid);

  std::filesystem::remove_all(firstPath, ec);
  std::filesystem::remove_all(secondPath, ec);
}

TEST(BcfViewpoint, SavesAndLoadsBcfArchive) {
  const auto snapshot = sampleSnapshot();
  auto secondSnapshot = snapshot;
  secondSnapshot.label = "Window review";
  secondSnapshot.selectedBimGuid = "4n1$window";
  secondSnapshot.selectedBimSourceId = "#44";
  secondSnapshot.camera.position = {10.0f, 11.0f, 12.0f};

  container::ui::bcf::BcfTopicFolder archive{};
  archive.markup.topic.guid = "archive-topic";
  archive.markup.topic.title = "Archive review";
  archive.markup.topic.status = "Open";
  archive.markup.topic.priority = "Normal";
  archive.markup.topic.labels = {"coordination", "envelope"};
  archive.markup.topic.tags = {"door", "window"};

  container::ui::bcf::BcfTopicViewpoint first{};
  first.markup.guid = "archive-viewpoint-a";
  first.markup.viewpointFile = "viewpoint-a.bcfv";
  first.markup.pins.push_back({
      .label = "Door pin",
      .hasLocation = true,
      .location = {1.0f, 2.0f, 3.0f},
      .ifcGuid = snapshot.selectedBimGuid,
      .sourceId = snapshot.selectedBimSourceId,
  });
  first.snapshot = snapshot;
  archive.viewpoints.push_back(first);

  container::ui::bcf::BcfTopicViewpoint second{};
  second.markup.guid = "archive-viewpoint-b";
  second.markup.viewpointFile = "viewpoint-b.bcfv";
  second.markup.pins.push_back({
      .label = "Window pin",
      .hasLocation = true,
      .location = {4.0f, 5.0f, 6.0f},
      .ifcGuid = secondSnapshot.selectedBimGuid,
      .sourceId = secondSnapshot.selectedBimSourceId,
  });
  second.snapshot = secondSnapshot;
  archive.viewpoints.push_back(second);

  archive.markup.comments.push_back({
      .guid = "archive-comment-a",
      .author = "Reviewer",
      .text = "Door archive comment",
      .viewpointGuid = "archive-viewpoint-a",
  });
  archive.markup.comments.push_back({
      .guid = "archive-comment-b",
      .author = "Reviewer",
      .text = "Window archive comment",
      .viewpointGuid = "archive-viewpoint-b",
  });

  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "container_bcf_topic.bcf";
  std::error_code ec;
  std::filesystem::remove(path, ec);

  ASSERT_TRUE(container::ui::bcf::SaveBcfArchive(archive, path));
  EXPECT_TRUE(std::filesystem::exists(path));

  const auto loaded = container::ui::bcf::LoadBcfArchive(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->markup.topic.guid, "archive-topic");
  EXPECT_EQ(loaded->markup.topic.title, "Archive review");
  EXPECT_EQ(loaded->markup.topic.status, "Open");
  EXPECT_EQ(loaded->markup.topic.priority, "Normal");
  ASSERT_EQ(loaded->markup.topic.labels.size(), 2u);
  EXPECT_EQ(loaded->markup.topic.labels.front(), "coordination");
  ASSERT_EQ(loaded->markup.topic.tags.size(), 2u);
  EXPECT_EQ(loaded->markup.topic.tags.back(), "window");

  ASSERT_EQ(loaded->markup.comments.size(), 2u);
  EXPECT_EQ(loaded->markup.comments.front().viewpointGuid,
            "archive-viewpoint-a");
  EXPECT_EQ(loaded->markup.comments.back().viewpointGuid,
            "archive-viewpoint-b");

  ASSERT_EQ(loaded->viewpoints.size(), 2u);
  ASSERT_TRUE(loaded->viewpoints.front().snapshot.has_value());
  EXPECT_EQ(loaded->viewpoints.front().snapshot->selectedBimGuid,
            snapshot.selectedBimGuid);
  ASSERT_TRUE(loaded->viewpoints.back().snapshot.has_value());
  EXPECT_EQ(loaded->viewpoints.back().snapshot->selectedBimGuid,
            secondSnapshot.selectedBimGuid);

  ASSERT_EQ(loaded->viewpoints.front().markup.pins.size(), 1u);
  EXPECT_EQ(loaded->viewpoints.front().markup.pins.front().guid,
            container::ui::bcf::StablePinGuid(
                snapshot.selectedBimGuid, snapshot.selectedBimSourceId,
                "archive-topic"));
  EXPECT_EQ(loaded->viewpoints.front().markup.pins.front().ifcGuid,
            snapshot.selectedBimGuid);
  ASSERT_EQ(loaded->viewpoints.back().markup.pins.size(), 1u);
  EXPECT_EQ(loaded->viewpoints.back().markup.pins.front().sourceId,
            secondSnapshot.selectedBimSourceId);

  std::filesystem::remove(path, ec);
}

TEST(BcfViewpoint, ArchiveImportCompletesVisualizationPinGuidWithTopic) {
  const auto snapshot = sampleSnapshot();

  const std::filesystem::path firstPath =
      std::filesystem::temp_directory_path() / "container_bcf_archive_a.bcf";
  const std::filesystem::path secondPath =
      std::filesystem::temp_directory_path() / "container_bcf_archive_b.bcf";
  std::error_code ec;
  std::filesystem::remove(firstPath, ec);
  std::filesystem::remove(secondPath, ec);

  const auto writeArchive = [&snapshot](const std::filesystem::path& path,
                                        std::string_view topicGuid) {
    const std::string markup =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<Markup>\n"
        "  <Topic Guid=\"" +
        std::string(topicGuid) +
        "\">\n"
        "    <Title>Imported archive</Title>\n"
        "  </Topic>\n"
        "  <Viewpoints>\n"
        "    <ViewPoint Guid=\"archive-viewpoint\" Viewpoint=\"viewpoint.bcfv\"/>\n"
        "  </Viewpoints>\n"
        "</Markup>\n";
    const std::string viewpoint =
        "<VisualizationInfo>\n"
        "  <PerspectiveCamera>\n"
        "    <CameraViewPoint><X>1</X><Y>2</Y><Z>3</Z></CameraViewPoint>\n"
        "    <CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>\n"
        "    <CameraUpVector><X>0</X><Y>1</Y><Z>0</Z></CameraUpVector>\n"
        "  </PerspectiveCamera>\n"
        "  <ContainerMarkup Guid=\"archive-viewpoint\">\n"
        "    <Pin Label=\"Door pin\" IfcGuid=\"" +
        snapshot.selectedBimGuid + "\" AuthoringToolId=\"" +
        snapshot.selectedBimSourceId +
        "\">\n"
        "      <Location><X>1</X><Y>2</Y><Z>3</Z></Location>\n"
        "    </Pin>\n"
        "  </ContainerMarkup>\n"
        "</VisualizationInfo>\n";

    mz_zip_archive zip{};
    const std::string archivePath = path.string();
    if (!mz_zip_writer_init_file(&zip, archivePath.c_str(), 0)) {
      return false;
    }
    bool ok = mz_zip_writer_add_mem(&zip, "topic/markup.bcf", markup.data(),
                                    markup.size(), MZ_BEST_COMPRESSION) &&
              mz_zip_writer_add_mem(&zip, "topic/viewpoint.bcfv",
                                    viewpoint.data(), viewpoint.size(),
                                    MZ_BEST_COMPRESSION) &&
              mz_zip_writer_finalize_archive(&zip);
    ok = mz_zip_writer_end(&zip) && ok;
    return ok;
  };

  ASSERT_TRUE(writeArchive(firstPath, "archive-topic-a"));
  ASSERT_TRUE(writeArchive(secondPath, "archive-topic-b"));

  const auto loadedFirst = container::ui::bcf::LoadBcfArchive(firstPath);
  const auto loadedSecond = container::ui::bcf::LoadBcfArchive(secondPath);
  ASSERT_TRUE(loadedFirst.has_value());
  ASSERT_TRUE(loadedSecond.has_value());
  ASSERT_EQ(loadedFirst->viewpoints.size(), 1u);
  ASSERT_EQ(loadedSecond->viewpoints.size(), 1u);
  ASSERT_EQ(loadedFirst->viewpoints.front().markup.pins.size(), 1u);
  ASSERT_EQ(loadedSecond->viewpoints.front().markup.pins.size(), 1u);

  const std::string firstGuid =
      loadedFirst->viewpoints.front().markup.pins.front().guid;
  const std::string secondGuid =
      loadedSecond->viewpoints.front().markup.pins.front().guid;
  EXPECT_EQ(firstGuid,
            container::ui::bcf::StablePinGuid(
                snapshot.selectedBimGuid, snapshot.selectedBimSourceId,
                "archive-topic-a"));
  EXPECT_EQ(secondGuid,
            container::ui::bcf::StablePinGuid(
                snapshot.selectedBimGuid, snapshot.selectedBimSourceId,
                "archive-topic-b"));
  EXPECT_NE(firstGuid, secondGuid);

  std::filesystem::remove(firstPath, ec);
  std::filesystem::remove(secondPath, ec);
}

TEST(BcfViewpoint, AppendsCommentToLoadedArchiveAndPreservesViewpoints) {
  const auto snapshot = sampleSnapshot();
  auto secondSnapshot = snapshot;
  secondSnapshot.label = "Frame review";
  secondSnapshot.selectedBimGuid = "3n1$frame";
  secondSnapshot.selectedBimSourceId = "#43";
  secondSnapshot.camera.position = {7.0f, 8.0f, 9.0f};

  container::ui::bcf::BcfTopicFolder archive{};
  archive.markup.topic.guid = "append-topic";
  archive.markup.topic.title = "Append comment review";
  archive.markup.topic.status = "Open";

  container::ui::bcf::BcfTopicViewpoint first{};
  first.markup.guid = "append-viewpoint-a";
  first.markup.viewpointFile = "viewpoint-a.bcfv";
  first.markup.pins.push_back({
      .label = "Door pin",
      .hasLocation = true,
      .location = {1.0f, 2.0f, 3.0f},
      .ifcGuid = snapshot.selectedBimGuid,
      .sourceId = snapshot.selectedBimSourceId,
  });
  first.snapshot = snapshot;
  archive.viewpoints.push_back(first);

  container::ui::bcf::BcfTopicViewpoint second{};
  second.markup.guid = "append-viewpoint-b";
  second.markup.viewpointFile = "viewpoint-b.bcfv";
  second.snapshot = secondSnapshot;
  archive.viewpoints.push_back(second);

  archive.markup.comments.push_back({
      .guid = "append-comment-a",
      .author = "Reviewer",
      .text = "Initial archive comment",
      .viewpointGuid = "append-viewpoint-a",
  });

  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "container_bcf_append.bcfzip";
  std::error_code ec;
  std::filesystem::remove(path, ec);

  ASSERT_TRUE(container::ui::bcf::SaveBcfArchive(archive, path));

  auto loaded = container::ui::bcf::LoadBcfArchive(path);
  ASSERT_TRUE(loaded.has_value());
  loaded->markup.comments.push_back({
      .guid = "append-comment-b",
      .author = "Coordinator",
      .text = "Follow-up after loading archive",
      .viewpointGuid = "append-viewpoint-b",
  });
  ASSERT_TRUE(container::ui::bcf::SaveBcfArchive(*loaded, path));

  const auto reloaded = container::ui::bcf::LoadBcfArchive(path);
  ASSERT_TRUE(reloaded.has_value());
  ASSERT_EQ(reloaded->markup.comments.size(), 2u);
  EXPECT_EQ(reloaded->markup.comments.back().text,
            "Follow-up after loading archive");
  EXPECT_EQ(reloaded->markup.comments.back().viewpointGuid,
            "append-viewpoint-b");
  ASSERT_EQ(reloaded->viewpoints.size(), 2u);
  ASSERT_TRUE(reloaded->viewpoints.front().snapshot.has_value());
  EXPECT_EQ(reloaded->viewpoints.front().snapshot->selectedBimGuid,
            snapshot.selectedBimGuid);
  ASSERT_TRUE(reloaded->viewpoints.back().snapshot.has_value());
  EXPECT_EQ(reloaded->viewpoints.back().snapshot->selectedBimGuid,
            secondSnapshot.selectedBimGuid);
  ASSERT_EQ(reloaded->viewpoints.front().markup.pins.size(), 1u);
  EXPECT_EQ(reloaded->viewpoints.front().markup.pins.front().label,
            "Door pin");

  std::filesystem::remove(path, ec);
}

TEST(BcfViewpoint, SanitizesUnsafeDotDotTopicGuidInArchivePath) {
  const auto snapshot = sampleSnapshot();

  container::ui::bcf::BcfTopicFolder archive{};
  archive.markup.topic.guid = "..";
  archive.markup.topic.title = "Unsafe topic guid";

  container::ui::bcf::BcfTopicViewpoint viewpoint{};
  viewpoint.markup.guid = "safe-viewpoint";
  viewpoint.markup.viewpointFile = "viewpoint.bcfv";
  viewpoint.snapshot = snapshot;
  archive.viewpoints.push_back(viewpoint);

  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / "container_bcf_dotdot.bcfzip";
  std::error_code ec;
  std::filesystem::remove(path, ec);

  ASSERT_TRUE(container::ui::bcf::SaveBcfArchive(archive, path));
  const std::vector<std::string> entries = archiveEntryNames(path);
  ASSERT_FALSE(entries.empty());
  EXPECT_NE(std::ranges::find(entries, "bcf.version"), entries.end());
  EXPECT_TRUE(std::ranges::any_of(entries, [](auto& name) { return name.ends_with("/markup.bcf"); }));
  EXPECT_TRUE(std::ranges::any_of(entries, [](auto& name) { return name.ends_with("/viewpoint.bcfv"); }));
  for (const std::string& entry : entries) {
    EXPECT_EQ(entry.find(".."), std::string::npos);
    EXPECT_FALSE(entry.starts_with("./"));
    EXPECT_FALSE(entry.starts_with("/"));
  }

  const auto loaded = container::ui::bcf::LoadBcfArchive(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->markup.topic.guid, "..");
  ASSERT_EQ(loaded->viewpoints.size(), 1u);
  ASSERT_TRUE(loaded->viewpoints.front().snapshot.has_value());
  EXPECT_EQ(loaded->viewpoints.front().snapshot->selectedBimGuid,
            snapshot.selectedBimGuid);

  std::filesystem::remove(path, ec);
}

TEST(BcfViewpoint, ExportsPinsAsIssueOverlayMarkers) {
  container::ui::bcf::BcfMarkup markup{};
  markup.topic.guid = "overlay-topic";

  container::ui::bcf::BcfViewpointMarkup first{};
  first.pins.push_back({
      .guid = "pin-a",
      .label = "Door issue",
      .hasLocation = true,
      .location = {1.0f, 2.0f, 3.0f},
      .ifcGuid = "2n1$example",
      .sourceId = "#42",
  });
  markup.viewpoints.push_back(first);

  container::ui::bcf::BcfViewpointMarkup second{};
  second.pins.push_back({
      .guid = "pin-b",
      .label = "Frame issue",
      .hasLocation = true,
      .location = {4.0f, 5.0f, 6.0f},
      .ifcGuid = "3n1$frame",
      .sourceId = "#43",
  });
  markup.viewpoints.push_back(second);

  const auto issuePins =
      container::renderer::exportBcfPinsAsIssueOverlayMarkers(markup);

  ASSERT_EQ(issuePins.size(), 2u);
  EXPECT_EQ(issuePins.front().label, "Door issue");
  EXPECT_EQ(issuePins.front().position, glm::vec3(1.0f, 2.0f, 3.0f));
  EXPECT_EQ(issuePins.front().ifcGuid, "2n1$example");
  EXPECT_EQ(issuePins.front().sourceId, "#42");
  EXPECT_EQ(issuePins.back().label, "Frame issue");
  EXPECT_EQ(issuePins.back().ifcGuid, "3n1$frame");
  EXPECT_EQ(issuePins.back().sourceId, "#43");

  container::renderer::BimCoordinationOverlayBuildOptions options{};
  options.spacesEnabled = false;
  options.mepXrayEnabled = false;
  options.clashesEnabled = false;
  options.issuePinsEnabled = true;
  const auto overlay = container::renderer::buildBimCoordinationOverlay(
      {.issuePins = issuePins, .options = options});

  ASSERT_EQ(overlay.markers.size(), 2u);
  EXPECT_EQ(overlay.markers.front().kind,
            container::renderer::BimCoordinationOverlayKind::IssuePin);
  EXPECT_EQ(overlay.markers.front().label, "Door issue");
  EXPECT_EQ(overlay.markers.front().position, glm::vec3(1.0f, 2.0f, 3.0f));
  EXPECT_EQ(overlay.markers.front().ifcGuid, "2n1$example");
  EXPECT_EQ(overlay.markers.front().sourceId, "#42");
  EXPECT_EQ(overlay.markers.back().ifcGuid, "3n1$frame");
  EXPECT_EQ(overlay.markers.back().sourceId, "#43");
}

TEST(BcfViewpoint, SkipsIssueOverlayPinsWithoutValidLocation) {
  constexpr const char* kMarkupWithMalformedPin = R"xml(
<Markup>
  <Topic Guid="malformed-topic">
    <Title>Malformed pin</Title>
  </Topic>
  <Viewpoints>
    <ViewPoint Guid="viewpoint-a">
      <ContainerMarkup>
        <Pin Guid="pin-without-location" Label="Missing location"
             IfcGuid="2n1$example" AuthoringToolId="#42"/>
      </ContainerMarkup>
    </ViewPoint>
  </Viewpoints>
</Markup>
)xml";

  const auto imported =
      container::ui::bcf::ImportMarkup(kMarkupWithMalformedPin);
  ASSERT_TRUE(imported.has_value());
  ASSERT_EQ(imported->viewpoints.size(), 1u);
  ASSERT_EQ(imported->viewpoints.front().pins.size(), 1u);
  EXPECT_FALSE(imported->viewpoints.front().pins.front().hasLocation);

  const auto issuePins =
      container::renderer::exportBcfPinsAsIssueOverlayMarkers(*imported);

  EXPECT_TRUE(issuePins.empty());

  container::ui::bcf::BcfMarkup manualMarkup{};
  container::ui::bcf::BcfViewpointMarkup viewpoint{};
  viewpoint.pins.push_back({
      .guid = "manual-default-pin",
      .label = "Manual missing location",
      .ifcGuid = "2n1$example",
      .sourceId = "#42",
  });
  manualMarkup.viewpoints.push_back(viewpoint);

  const auto manualIssuePins =
      container::renderer::exportBcfPinsAsIssueOverlayMarkers(manualMarkup);
  EXPECT_TRUE(manualIssuePins.empty());
}

TEST(BcfViewpoint, RoundTripsMarkupPolylineAndSnapshot) {
  const auto snapshot = sampleSnapshot();

  container::ui::bcf::BcfTopicFolder topic{};
  topic.markup.topic.guid = "polyline-topic";
  topic.markup.topic.title = "Polyline review";

  container::ui::bcf::BcfTopicViewpoint viewpoint{};
  viewpoint.markup.guid = "polyline-viewpoint";
  viewpoint.markup.viewpointFile = "polyline-viewpoint.bcfv";
  viewpoint.markup.lines.push_back({
      .guid = "line-a",
      .start = {1.0f, 2.0f, 3.0f},
      .end = {4.0f, 5.0f, 6.0f},
      .color = {0.2f, 0.4f, 0.8f},
      .label = "Clearance path A",
  });
  viewpoint.markup.lines.push_back({
      .guid = "line-b",
      .start = {4.0f, 5.0f, 6.0f},
      .end = {7.0f, 8.0f, 9.0f},
      .color = {0.8f, 0.4f, 0.2f},
      .label = "Clearance path B",
  });
  viewpoint.snapshot = snapshot;
  topic.viewpoints.push_back(viewpoint);

  const std::string visualizationXml =
      container::ui::bcf::ExportVisualizationInfo(snapshot, viewpoint.markup);
  EXPECT_NE(visualizationXml.find("<Lines>"), std::string::npos);
  EXPECT_NE(visualizationXml.find("<StartPoint>"), std::string::npos);
  EXPECT_EQ(visualizationXml.find("<MarkupLine"), std::string::npos);

  const std::filesystem::path folderPath =
      std::filesystem::temp_directory_path() / "container_bcf_polyline_folder";
  std::error_code ec;
  std::filesystem::remove_all(folderPath, ec);
  ASSERT_TRUE(container::ui::bcf::SaveTopicFolder(topic, folderPath));

  const auto loadedFolder = container::ui::bcf::LoadTopicFolder(folderPath);
  ASSERT_TRUE(loadedFolder.has_value());
  ASSERT_EQ(loadedFolder->viewpoints.size(), 1u);
  ASSERT_TRUE(loadedFolder->viewpoints.front().snapshot.has_value());
  EXPECT_EQ(loadedFolder->viewpoints.front().snapshot->selectedBimGuid,
            snapshot.selectedBimGuid);
  ASSERT_EQ(loadedFolder->viewpoints.front().markup.lines.size(), 2u);
  EXPECT_EQ(loadedFolder->viewpoints.front().markup.lines.back().guid,
            "line-b");
  const auto& firstLine = loadedFolder->viewpoints.front().markup.lines.front();
  EXPECT_EQ(firstLine.guid, "line-a");
  EXPECT_EQ(firstLine.label, "Clearance path A");
  EXPECT_EQ(firstLine.start, glm::vec3(1.0f, 2.0f, 3.0f));
  EXPECT_EQ(firstLine.end, glm::vec3(4.0f, 5.0f, 6.0f));
  EXPECT_EQ(firstLine.color, glm::vec3(0.2f, 0.4f, 0.8f));

  const std::filesystem::path archivePath =
      std::filesystem::temp_directory_path() /
      "container_bcf_polyline.bcfzip";
  std::filesystem::remove(archivePath, ec);
  ASSERT_TRUE(container::ui::bcf::SaveBcfArchive(topic, archivePath));

  const auto loadedArchive = container::ui::bcf::LoadBcfArchive(archivePath);
  ASSERT_TRUE(loadedArchive.has_value());
  ASSERT_EQ(loadedArchive->viewpoints.size(), 1u);
  ASSERT_TRUE(loadedArchive->viewpoints.front().snapshot.has_value());
  EXPECT_EQ(loadedArchive->viewpoints.front().snapshot->label, snapshot.label);
  ASSERT_EQ(loadedArchive->viewpoints.front().markup.lines.size(), 2u);
  EXPECT_EQ(loadedArchive->viewpoints.front().markup.lines.back().label,
            "Clearance path B");
  EXPECT_EQ(loadedArchive->viewpoints.front().markup.lines.back().end,
            glm::vec3(7.0f, 8.0f, 9.0f));

  std::filesystem::remove_all(folderPath, ec);
  std::filesystem::remove(archivePath, ec);
}

TEST_F(BcfProjectArchiveTest, StandardClippingUsesMetresAndTheInvisibleDirection) {
  auto snapshot = sampleSnapshot();
  snapshot.metresPerRendererUnit = 0.001;
  snapshot.selectedBimGuid = "2n1$beam00000000000000";
  snapshot.projection = container::ui::ViewpointProjectionState{
      .orthographic = true, .orthographicViewHeight = 3500.0f, .aspectRatio = 1.5f};
  snapshot.visibility = container::ui::ViewpointComponentVisibility{
      .defaultVisibility = false, .exceptions = {{snapshot.selectedBimGuid, "#42"}}};

  for (const double sign : {-1.0, 1.0}) {
    snapshot.clippingPlanes = std::vector<glm::dvec4>{{0.0, sign, 0.0, -12000.0 * sign}};
    const auto exported = bcf::ExportVisualizationInfo(snapshot);
    ASSERT_FALSE(exported.empty());
    const auto imported = bcf::ImportVisualizationInfo(exported);
    ASSERT_TRUE(imported);
    ASSERT_TRUE(imported->standardMetricCoordinates);
    EXPECT_EQ(imported->camera.position, glm::vec3(0.001f, 0.002f, 0.003f));
    ASSERT_TRUE(imported->projection);
    EXPECT_FLOAT_EQ(imported->projection->orthographicViewHeight, 3.5f);
    EXPECT_EQ(imported->selectedBimGuid, snapshot.selectedBimGuid);
    ASSERT_TRUE(imported->visibility);
    EXPECT_FALSE(imported->visibility->defaultVisibility);
    ASSERT_EQ(imported->visibility->exceptions.size(), 1u);
    EXPECT_EQ(imported->visibility->exceptions.front().guid, snapshot.selectedBimGuid);
    ASSERT_TRUE(imported->clippingPlanes);
    ASSERT_EQ(imported->clippingPlanes->size(), 1u);
    const auto plane = imported->clippingPlanes->front();
    EXPECT_EQ(glm::dvec3(plane), glm::dvec3(0.0, sign, 0.0));
    EXPECT_DOUBLE_EQ(plane.w, -12.0 * sign);
    EXPECT_GT(glm::dot(plane, glm::dvec4(0.0, 12.0 + sign, 0.0, 1.0)), 0.0);
    EXPECT_LT(glm::dot(plane, glm::dvec4(0.0, 12.0 - sign, 0.0, 1.0)), 0.0);
  }
}

TEST_F(BcfProjectArchiveTest, PreservesSectionBoxAndEditorStateThroughFolderAndArchive) {
  auto snapshot = sampleSnapshot();
  snapshot.metresPerRendererUnit = 0.001;
  snapshot.clippingPlanes = std::vector<glm::dvec4>{
      {1, 0, 0, -1000}, {-1, 0, 0, 5000}, {0, 1, 0, -2000},
      {0, -1, 0, 6000}, {0, 0, 1, -3000}, {0, 0, -1, 7000}};
  snapshot.bimModelSourceFingerprints = {{std::string(64, 'c'), 1135}, {std::string(64, 'd'), 48410}};
  snapshot.presentation.emplace();
  snapshot.presentation->boxClip = {.enabled = true, .min = {1000, 2000, 3000}, .max = {5000, 6000, 7000}};
  snapshot.presentation->floorPlan.enabled = true;
  snapshot.presentation->floorPlan.elevationMode = container::ui::BimFloorPlanElevationMode::SourceElevation;
  snapshot.presentation->serviceRoutes = container::renderer::BimServiceRouteOverlaySettings{
      true, false, true, container::renderer::BimServiceRouteProjection::ProjectedPlan};
  snapshot.presentation->clipCapHatching.hatchingPreview = true;
  snapshot.presentation->clipCapHatching.hatchSpacing = 0.75f;
  snapshot.presentation->layers.spaceLayerVisible = true;
  snapshot.presentation->componentVisibility = container::ui::ViewpointComponentVisibility{
      .defaultVisibility = true, .exceptions = {{"hidden-guid", "#51"}}};

  const auto standard = bcf::ImportVisualizationInfo(bcf::ExportVisualizationInfo(snapshot));
  ASSERT_TRUE(standard);
  ASSERT_TRUE(standard->clippingPlanes);
  ASSERT_EQ(standard->clippingPlanes->size(), 6u);
  for (const auto& plane : *standard->clippingPlanes) {
    EXPECT_GT(glm::dot(plane, glm::dvec4(2, 3, 4, 1)), 0.0);
  }
  EXPECT_LT(glm::dot((*standard->clippingPlanes)[0], glm::dvec4(0, 3, 4, 1)), 0.0);

  bcf::BcfTopicFolder topic;
  topic.markup.topic.guid = "box-topic";
  topic.markup.topic.title = "Section box";
  topic.viewpoints.push_back({.snapshot = snapshot});
  const auto folderPath = directory / "topic";
  const auto archivePath = directory / "topic.bcfzip";
  ASSERT_TRUE(bcf::SaveTopicFolder(topic, folderPath));
  ASSERT_TRUE(bcf::SaveBcfArchive(topic, archivePath));
  for (const auto& stored : {bcf::LoadTopicFolder(folderPath), bcf::LoadBcfArchive(archivePath)}) {
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->markup.topic.guid, topic.markup.topic.guid);
    ASSERT_EQ(stored->viewpoints.size(), 1u);
    ASSERT_TRUE(stored->viewpoints.front().snapshot);
    const auto& actual = *stored->viewpoints.front().snapshot;
    EXPECT_EQ(actual.bimModelSourceFingerprints, snapshot.bimModelSourceFingerprints);
    ASSERT_TRUE(actual.clippingPlanes);
    ASSERT_EQ(actual.clippingPlanes->size(), 6u);
    for (size_t i = 0; i < actual.clippingPlanes->size(); ++i)
      EXPECT_DOUBLE_EQ((*actual.clippingPlanes)[i].w, (*snapshot.clippingPlanes)[i].w);
    EXPECT_FALSE(actual.standardMetricCoordinates);
    EXPECT_DOUBLE_EQ(actual.metresPerRendererUnit, 0.001);
    ASSERT_TRUE(actual.presentation);
    EXPECT_TRUE(actual.presentation->boxClip.enabled);
    EXPECT_EQ(actual.presentation->boxClip.max, snapshot.presentation->boxClip.max);
    EXPECT_TRUE(actual.presentation->floorPlan.enabled);
    EXPECT_EQ(actual.presentation->floorPlan.elevationMode,
              container::ui::BimFloorPlanElevationMode::SourceElevation);
    ASSERT_TRUE(actual.presentation->serviceRoutes);
    EXPECT_EQ(actual.presentation->serviceRoutes, snapshot.presentation->serviceRoutes);
    EXPECT_TRUE(actual.presentation->clipCapHatching.hatchingPreview);
    EXPECT_FLOAT_EQ(actual.presentation->clipCapHatching.hatchSpacing, 0.75f);
    EXPECT_TRUE(actual.presentation->layers.spaceLayerVisible);
    ASSERT_TRUE(actual.presentation->componentVisibility);
    ASSERT_EQ(actual.presentation->componentVisibility->exceptions.size(), 1u);
    EXPECT_EQ(actual.presentation->componentVisibility->exceptions.front().sourceId, "#51");
  }
  snapshot.presentation->boxClip.invert = true;
  EXPECT_TRUE(bcf::ExportVisualizationInfo(snapshot).empty());
}

TEST_F(BcfProjectArchiveTest, StandardClippingWinsOverAStaleCompanion) {
  auto snapshot = sampleSnapshot();
  snapshot.metresPerRendererUnit = 0.001;
  snapshot.projection = container::ui::ViewpointProjectionState{
      .clipRange = container::ui::ViewpointClipRange{0.25f, 1500.0f, false}, .fixedAspect = true};
  snapshot.clippingPlanes = std::vector<glm::dvec4>{{0.0, -1.0, 0.0, 12000.0}};
  snapshot.presentation.emplace();
  snapshot.presentation->sectionPlane = {.enabled = true, .normal = {0, -1, 0}, .offset = 12000.0f};
  const auto path = directory / "changed.bcfv";
  ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
  std::string xml = bcf::ExportVisualizationInfo(snapshot);
  const auto height = xml.find("<Z>12</Z>");
  ASSERT_NE(height, std::string::npos);
  xml.replace(height, std::string_view("<Z>12</Z>").size(), "<Z>15</Z>");
  {
    std::ofstream changed(path, std::ios::binary);
    changed << xml;
    ASSERT_TRUE(changed);
  }
  const auto independentlyChanged = bcf::LoadVisualizationInfo(path);
  ASSERT_TRUE(independentlyChanged);
  EXPECT_TRUE(independentlyChanged->standardMetricCoordinates);
  EXPECT_FALSE(independentlyChanged->presentation);
  ASSERT_TRUE(independentlyChanged->projection);
  EXPECT_FALSE(independentlyChanged->projection->clipRange);
  EXPECT_FALSE(independentlyChanged->projection->fixedAspect);
  ASSERT_TRUE(independentlyChanged->clippingPlanes);
  ASSERT_EQ(independentlyChanged->clippingPlanes->size(), 1u);
  EXPECT_DOUBLE_EQ(independentlyChanged->clippingPlanes->front().w, 15.0);
}

TEST_F(BcfProjectArchiveTest, RestoresPreviousCompanionIfVisualizationPublicationFails) {
  auto snapshot = sampleSnapshot();
  const auto path = directory / "protected.bcfv";
  ASSERT_TRUE(bcf::SaveVisualizationInfo(snapshot, path));
  const auto previousXml = directory / "previous.bcfv";
  std::filesystem::rename(path, previousXml);
  ASSERT_TRUE(std::filesystem::create_directory(path));
  snapshot.label = "Should not replace the previous metadata";
  EXPECT_FALSE(bcf::SaveVisualizationInfo(snapshot, path));
  ASSERT_TRUE(std::filesystem::remove(path));
  std::filesystem::rename(previousXml, path);
  const auto restored = bcf::LoadVisualizationInfo(path);
  ASSERT_TRUE(restored);
  EXPECT_EQ(restored->label, sampleSnapshot().label);
}
