#include "Container/utility/ReviewProject.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/BimCoordinationReport.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <numbers>
#include <stdexcept>

namespace container::util {
namespace {

namespace fs = std::filesystem;

std::string ReadText(const fs::path &path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

class ReviewProjectTest : public testing::Test {
protected:
  void SetUp() override {
    const auto serial = std::chrono::steady_clock::now().time_since_epoch().count();
    fixture = fs::temp_directory_path() / ("container-review-project-" + std::to_string(serial));
    folder = fixture / "original";
    manifest = folder / "coordination.vsrproject";
    primary = folder / "assets" / "plant.gltf";
    bim = folder / "assets" / pathFromUtf8("étage.ifc");
    dependency = folder / "assets" / "buffers" / "plant.bin";
    texture = folder / "assets" / "plant.png";
    annotation = folder / "notes" / "review.bcfzip";
    fs::create_directories(dependency.parent_path());
    fs::create_directory(annotation.parent_path());
    writeFileAtomically(primary, "primary glTF");
    writeFileAtomically(bim, "structural IFC");
    writeFileAtomically(dependency, "vertex payload");
    writeFileAtomically(texture, "texture payload");
    writeFileAtomically(annotation, "annotations");
  }

  void TearDown() override {
    std::error_code error;
    fs::remove_all(fixture, error);
  }

  ReviewProject Project() const {
    constexpr std::array<double, 16> matrix{
        -1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 3, 0, 1.25, -2.5, 5, 1};
    ReviewProject project;
    project.sources.push_back({
        .key = "primary", .kind = ReviewProjectSourceKind::PrimaryGltf, .path = primary,
        .fingerprint = FingerprintFileContent(primary), .importScale = 1.25, .metresPerSourceUnit = 1.0,
        .gltfScene = 3u, .placementMatrix = matrix,
        .dependencies = {{"buffers/plant.bin", FingerprintFileContent(dependency)},
                         {"plant.png", FingerprintFileContent(texture)}},
    });
    project.sources.push_back({
        .key = "bim", .kind = ReviewProjectSourceKind::BimModel, .path = bim,
        .fingerprint = FingerprintFileContent(bim), .importScale = 2.0, .metresPerSourceUnit = .001,
        .placementTranslation = {48.25, 3.5, -8.125},
    });
    project.viewpointStateXml = "<ContainerSnapshot><Camera/><Box invert=\"true\"/></ContainerSnapshot>";
    project.selection = ReviewProjectSelection{
        .sourceKey = "bim", .fingerprint = ReviewProjectSourceRevision(project.sources[1]),
        .ifcGuid = "2kRTs98J1DoyIGseRfnQys", .ifcSourceId = "architecture",
    };
    project.annotationPaths = {annotation};
    return project;
  }

  ReviewSceneObjects SceneObjects() const {
    using Node = ReviewSceneNodeKind;
    using Asset = ReviewSceneAssetKind;
    ReviewSceneObjects objects;
    objects.assets = {
        {.id = "plant", .kind = Asset::Gltf, .path = primary, .fingerprint = FingerprintFileContent(primary),
         .dependencies = {{"buffers/plant.bin", FingerprintFileContent(dependency)}},
         .metresPerSourceUnit = 1.0, .gltfScene = 2},
        {.id = "architecture", .kind = Asset::Bim, .path = bim, .fingerprint = FingerprintFileContent(bim),
         .metresPerSourceUnit = 0.001},
        {.id = "illustration", .kind = Asset::Image, .path = texture, .fingerprint = FingerprintFileContent(texture),
         .width = 320, .height = 180},
    };
    objects.nodes = {
        {.id = 111, .name = "Visible mesh", .kind = Node::Model, .asset = "plant"},
        {.id = 222, .name = "Second mesh instance", .kind = Node::Model, .parent = 111, .asset = "plant",
         .localTransform = {-1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 3, 0, 10.25, 2, -3, 1}},
        {.id = 333, .name = "Building", .kind = Node::Model, .asset = "architecture"},
        {.id = 444, .name = "Survey point", .kind = Node::Point, .parent = 222, .vertices = {{{0.125, -2.0, 3.75}}}},
        {.id = 555, .name = "Water route", .kind = Node::Polyline, .parent = 333,
         .vertices = {{{0, 0.25, 0}}, {{0, 0.25, 8.5}}, {{4.5, 0.25, 8.5}}}},
        {.id = 666, .name = "Access sign", .kind = Node::Sign, .parent = 333,
         .text = "Portail nord", .dimensions = {1.6, 0.8}},
        {.id = 777, .name = "Site photo", .kind = Node::Image, .parent = 666, .asset = "illustration",
         .dimensions = {3.2, 1.8}},
        {.id = 888, .name = "Hand-off note", .kind = Node::Note, .visible = false, .parent = 777,
         .text = "Étage supérieur\r\nCheck signage\n\tNotes on routing"},
    };
    return objects;
  }

  ReviewProject CameraProject() const {
    auto project = Project();
    auto &objects = project.sceneObjects;
    objects = SceneObjects();
    const auto session = folder / "recordings" / "session.json";
    const auto standalone = folder / "recordings" / "operator.MP4";
    const auto segment = session.parent_path() / "north" / "000001.mp4";
    const auto receipt = session.parent_path() / "north" / "000001.json";
    fs::create_directories(segment.parent_path());
    writeFileAtomically(session, "session metadata");
    writeFileAtomically(standalone, "standalone MP4 fixture bytes");
    writeFileAtomically(segment, "committed MP4 fixture bytes");
    writeFileAtomically(receipt, "segment receipt fixture bytes");
    objects.assets.push_back({.id = "recorded-run", .kind = ReviewSceneAssetKind::CameraSession, .path = session,
        .fingerprint = FingerprintFileContent(session),
        .dependencies = {{"north/000001.mp4", FingerprintFileContent(segment)},
                         {"north/000001.json", FingerprintFileContent(receipt)}}});
    objects.assets.push_back({.id = "operator-file", .kind = ReviewSceneAssetKind::VideoFile, .path = standalone,
        .fingerprint = FingerprintFileContent(standalone)});
    objects.nodes.push_back({
        .id = 999, .name = "Inspection feed", .kind = ReviewSceneNodeKind::Video, .asset = "recorded-run",
        .localTransform = {-1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 3, 0, 1, 2, 3, 1}, .dimensions = {3.2, 1.8},
        .attachment = ReviewSceneAttachment{.instance = 111, .sourceKey = "plant",
            .revision = ReviewSceneAssetRevision(objects.assets.front()), .occurrence = "mesh/2/0"},
        .video = ReviewSceneVideo{.robotId = "robot-01", .cameraId = "Caméra Nord", .positionNs = -234'567'890,
            .sessionTime = true, .speed = 2.0},
    });
    project.cameraLayout = ReviewCameraLayout{
        .tiles = {{.id = 30, .source = ReviewCameraSource::Archive, .asset = "recorded-run", .robotId = "robot-01",
                   .cameraId = "Caméra Nord", .positionNs = 325'000'000, .followSession = true, .speed = .5},
                  {.id = 1, .source = ReviewCameraSource::Archive, .asset = "recorded-run", .robotId = "robot-01",
                   .cameraId = "second", .positionNs = 9'007'199'254'740'993LL, .speed = 1.25},
                  {.id = 22, .source = ReviewCameraSource::Live, .robotId = "lab/robot", .cameraId = "front",
                   .followSession = true},
                  {.id = 4, .source = ReviewCameraSource::File, .asset = "operator-file", .positionNs = -17, .speed = 8.0}},
        .sessionAsset = "recorded-run", .pinnedTile = 1, .columns = 3, .visible = true,
        .sessionPositionNs = std::numeric_limits<int64_t>::min(), .sessionSpeed = .125,
    };
    return project;
  }

  fs::path fixture, folder, manifest, primary, bim, dependency, texture, annotation;
};

TEST_F(ReviewProjectTest, MovesMultipleSourcesAndNativeViewTogether) {
  auto original = Project();
  original.viewpointXml =
      "<VisualizationInfo><OrthogonalCamera>"
      "<CameraViewPoint><X>1</X><Y>2</Y><Z>3</Z></CameraViewPoint>"
      "<CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>"
      "<CameraUpVector><X>0</X><Y>1</Y><Z>0</Z></CameraUpVector>"
      "<ViewToWorldScale>12</ViewToWorldScale>"
      "</OrthogonalCamera></VisualizationInfo>";
  original.viewpointStateXml =
      "<VisualizationInfo><ContainerSnapshot><Camera/>"
      "<ViewpointPresentation><ServiceRoutes Enabled=\"true\" Plumbing=\"false\" "
      "Electrical=\"true\" Projection=\"projected-plan\"/>"
      "</ViewpointPresentation></ContainerSnapshot></VisualizationInfo>";
  SaveReviewProject(manifest, original);
  const auto bytes = ReadText(manifest);
  EXPECT_NE(bytes.find("\"assets/plant.gltf\""), std::string::npos);
  EXPECT_NE(bytes.find("\"assets/étage.ifc\""), std::string::npos);
  EXPECT_NE(bytes.find("\"notes/review.bcfzip\""), std::string::npos);
  EXPECT_EQ(bytes.find("original"), std::string::npos);

  const auto moved = fixture / "moved";
  fs::rename(folder, moved);
  const auto loaded = LoadReviewProject(moved / manifest.filename());
  ASSERT_EQ(loaded.sources.size(), 2u);
  EXPECT_EQ(loaded.sources[0].key, "primary");
  EXPECT_EQ(loaded.sources[0].path, moved / "assets" / primary.filename());
  EXPECT_EQ(loaded.sources[0].gltfScene, 3u);
  EXPECT_EQ(loaded.sources[0].placementMatrix, original.sources[0].placementMatrix);
  EXPECT_EQ(loaded.sources[1].path, moved / "assets" / bim.filename());
  EXPECT_EQ(loaded.sources[1].key, "bim");
  EXPECT_EQ(loaded.sources[1].placementTranslation, original.sources[1].placementTranslation);
  EXPECT_EQ(loaded.sources[1].metresPerSourceUnit, 0.001);
  EXPECT_EQ(loaded.sources[1].importScale, 2.0);
  EXPECT_EQ(loaded.viewpointXml, original.viewpointXml);
  EXPECT_EQ(loaded.viewpointStateXml, original.viewpointStateXml);
  ASSERT_TRUE(loaded.selection);
  EXPECT_EQ(loaded.selection->sourceKey, "bim");
  EXPECT_EQ(loaded.selection->ifcGuid, original.selection->ifcGuid);
  EXPECT_EQ(loaded.selection->ifcSourceId, "architecture");
  EXPECT_EQ(loaded.selection->fingerprint, loaded.sources[1].fingerprint);
  ASSERT_EQ(loaded.annotationPaths.size(), 1u);
  EXPECT_EQ(loaded.annotationPaths[0], moved / "notes" / annotation.filename());
  for (const auto &source : loaded.sources)
    EXPECT_EQ(InspectReviewProjectSource(source).status, ReviewProjectSourceStatus::Identical);
}

TEST_F(ReviewProjectTest, SavesBimSelectionWithOnlyStableSourceId) {
  auto original = Project();
  original.selection->ifcGuid.clear();
  original.selection->ifcSourceId = "#42";
  SaveReviewProject(manifest, original);
  const auto loaded = LoadReviewProject(manifest);
  ASSERT_TRUE(loaded.selection);
  EXPECT_TRUE(loaded.selection->ifcGuid.empty());
  EXPECT_EQ(loaded.selection->ifcSourceId, "#42");
  EXPECT_EQ(loaded.selection->fingerprint, original.selection->fingerprint);
}

TEST_F(ReviewProjectTest, DistinguishesMissingSameNamedUnrelatedAndIdenticalRelinks) {
  const auto original = Project();
  SaveReviewProject(manifest, original);
  const auto loaded = LoadReviewProject(manifest);
  const auto &source = loaded.sources[1];
  const auto movedFolder = fixture / "moved";
  fs::create_directory(movedFolder);
  const auto candidate = movedFolder / bim.filename();
  fs::rename(bim, candidate);
  EXPECT_EQ(InspectReviewProjectSource(source).status, ReviewProjectSourceStatus::Missing);
  const auto identical = InspectReviewProjectSource(source, candidate);
  EXPECT_EQ(identical.status, ReviewProjectSourceStatus::Identical);
  EXPECT_EQ(identical.fingerprint, source.fingerprint);
  EXPECT_EQ(identical.path, candidate);

  writeFileAtomically(candidate, "unrelated IFC!");
  const auto changed = InspectReviewProjectSource(source, candidate);
  EXPECT_EQ(changed.status, ReviewProjectSourceStatus::Changed);
  EXPECT_EQ(changed.problemPath, candidate);
  ASSERT_TRUE(changed.fingerprint);
  EXPECT_EQ(changed.fingerprint->byteSize, source.fingerprint.byteSize);
  EXPECT_NE(changed.fingerprint->digest, source.fingerprint.digest);
  EXPECT_EQ(InspectReviewProjectSource(source, movedFolder).status, ReviewProjectSourceStatus::Unreadable);
  EXPECT_EQ(source.path, bim);

  auto accepted = loaded;
  accepted.sources[1].path = candidate;
  accepted.sources[1].fingerprint = *changed.fingerprint;
  SaveReviewProject(manifest, accepted);
  const auto reopened = LoadReviewProject(manifest);
  EXPECT_EQ(reopened.sources[1].key, "bim");
  EXPECT_EQ(InspectReviewProjectSource(reopened.sources[1]).status, ReviewProjectSourceStatus::Identical);
  ASSERT_TRUE(reopened.selection);
  EXPECT_EQ(reopened.selection->sourceKey, reopened.sources[1].key);
  EXPECT_NE(reopened.selection->fingerprint, ReviewProjectSourceRevision(reopened.sources[1]));
}

TEST_F(ReviewProjectTest, PinsExternalGltfResourcesAndKeepsAuthoredSelectionIdentity) {
  auto original = Project();
  auto &source = original.sources[0];
  const auto revision = ReviewProjectSourceRevision(source);
  EXPECT_NE(revision, source.fingerprint);
  std::ranges::reverse(source.dependencies);
  EXPECT_EQ(ReviewProjectSourceRevision(source), revision);
  original.selection = ReviewProjectSelection{.sourceKey = "primary", .fingerprint = revision,
      .gltfSourceNode = 7, .gltfPrimitive = 2, .gltfInstance = 4, .gltfScene = 3};
  SaveReviewProject(manifest, original);
  const auto loaded = LoadReviewProject(manifest);
  ASSERT_TRUE(loaded.selection);
  EXPECT_EQ(loaded.selection->gltfSourceNode, 7u);
  EXPECT_EQ(loaded.selection->gltfPrimitive, 2u);
  EXPECT_EQ(loaded.selection->gltfInstance, 4u);
  EXPECT_EQ(loaded.selection->gltfScene, 3u);
  EXPECT_EQ(loaded.selection->fingerprint, ReviewProjectSourceRevision(loaded.sources[0]));

  const auto canonicalDependency = fs::canonical(dependency);
  fs::remove(dependency);
  const auto missing = InspectReviewProjectSource(loaded.sources[0]);
  EXPECT_EQ(missing.status, ReviewProjectSourceStatus::Missing);
  EXPECT_EQ(missing.fingerprint, source.fingerprint);
  EXPECT_EQ(missing.problemPath, canonicalDependency);
  writeFileAtomically(dependency, "edited payload");
  const auto changed = InspectReviewProjectSource(loaded.sources[0]);
  EXPECT_EQ(changed.status, ReviewProjectSourceStatus::Changed);
  EXPECT_EQ(changed.fingerprint, source.fingerprint);
  EXPECT_EQ(changed.problemPath, canonicalDependency);
  source.dependencies[1].fingerprint = FingerprintFileContent(dependency);
  EXPECT_NE(ReviewProjectSourceRevision(source), revision);
}

TEST_F(ReviewProjectTest, SaveScopePreservesSourceAndExistingManifestOnFailure) {
  auto original = Project();
  SaveReviewProject(manifest, original);
  const auto bytes = ReadText(manifest);
  const auto fingerprint = FingerprintFileContent(primary);
  EXPECT_THROW(SaveReviewProject(primary, original), std::invalid_argument);
  EXPECT_THROW(SaveReviewProject(dependency, original), std::invalid_argument);
  EXPECT_THROW(SaveReviewProject(annotation, original), std::invalid_argument);
  EXPECT_EQ(FingerprintFileContent(primary), fingerprint);

  auto broken = original;
  broken.sources[1].key = "primary";
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);
  broken = original;
  (*broken.sources[0].placementMatrix)[15] = 0;
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);
  broken = original;
  broken.sources[1].gltfScene = 3u;
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);
  broken = original;
  broken.sources[1].placementTranslation[2] = std::numeric_limits<double>::infinity();
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);

  auto stranded = manifest;
  stranded += ".tmp-interrupted";
  writeFileAtomically(stranded, "{\"version\":");
#ifdef _WIN32
  const auto locked = CreateFileW(manifest.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(locked, INVALID_HANDLE_VALUE);
  original.viewpointStateXml = "<replacement/>";
  EXPECT_THROW(SaveReviewProject(manifest, original), std::runtime_error);
  EXPECT_TRUE(CloseHandle(locked));
#endif
  EXPECT_EQ(ReadText(manifest), bytes);
  EXPECT_EQ(LoadReviewProject(manifest).sources[1].key, "bim");
}

TEST_F(ReviewProjectTest, ReturnsExactFileFingerprintOnlyForAnAcceptedProject) {
  SaveReviewProject(manifest, Project());
  const auto bytes = ReadText(manifest);
  const auto original = FingerprintFileContent(manifest);
  writeFileAtomically(manifest, "\t" + bytes + "\r\n");
  ContentFingerprint observed;
  EXPECT_NO_THROW((void)LoadReviewProject(manifest, &observed));
  EXPECT_NE(observed, original);
  const auto expected = FingerprintFileContent(manifest);
  EXPECT_EQ(observed, expected);
  for (const auto &invalid : {bytes + "{", std::string("{}"), std::string("{\"version\":1,\"version\":1}")}) {
    writeFileAtomically(manifest, invalid);
    EXPECT_THROW((void)LoadReviewProject(manifest, &observed), std::invalid_argument);
    EXPECT_EQ(observed, expected);
  }
}

TEST_F(ReviewProjectTest, RejectsDuplicateFieldsAndUnsupportedVersion) {
  SaveReviewProject(manifest, Project());
  const auto bytes = ReadText(manifest);
  writeFileAtomically(manifest, "{\"version\":1," + bytes.substr(1));
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  auto future = bytes;
  const auto version = future.find("\"version\": 3");
  ASSERT_NE(version, std::string::npos);
  future.replace(version + std::string_view("\"version\": ").size(), 1, "17");
  writeFileAtomically(manifest, future);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  const auto report = ValidateReviewProjectFile(manifest, true);
  EXPECT_EQ(report.projectVersion, 17u);
  EXPECT_EQ(report.stage, ReviewProjectValidationStage::Structure);
  EXPECT_EQ(report.pointer, "/version");
  EXPECT_FALSE(report.inspected);
}

TEST_F(ReviewProjectTest, ValidationScopesAttachmentsToTheirRecordedModelAndRevision) {
  auto project = Project();
  project.sceneObjects = SceneObjects();
  // A base BIM source and a placed glTF asset can share the same spelling.
  project.sources[1].key = project.selection->sourceKey = "plant";
  auto &note = project.sceneObjects.nodes.back();
  note.parent.reset();
  note.attachment = ReviewSceneAttachment{
      .instance = 222, .sourceKey = "plant", .revision = ReviewSceneAssetRevision(project.sceneObjects.assets.front()),
      .occurrence = "mesh/2[9]"};
  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  const auto check = [&](ReviewProjectLocalStatus expected) {
    const auto report = ValidateReviewProjectFile(manifest, true);
    ASSERT_TRUE(report.manifestValid()) << report.message;
    EXPECT_EQ(report.projectVersion, 11u);
    const auto found = std::ranges::find(report.checks, "/sceneObjects/nodes/7/attachment",
                                         &ReviewProjectLocalCheck::pointer);
    ASSERT_NE(found, report.checks.end());
    EXPECT_EQ(found->status, expected);
    EXPECT_EQ(found->path, primary);
    EXPECT_EQ(ReadText(manifest), bytes);
  };
  check(ReviewProjectLocalStatus::Identical);
  writeFileAtomically(bim, "another BIM revision");
  check(ReviewProjectLocalStatus::Identical);
  writeFileAtomically(dependency, "new mesh revision");
  check(ReviewProjectLocalStatus::Changed);
  fs::remove(primary);
  check(ReviewProjectLocalStatus::Unresolved);
  EXPECT_EQ(LoadReviewProject(manifest).sceneObjects, project.sceneObjects);
}

TEST_F(ReviewProjectTest, AuthoredObjectsTravelWithPortableAssetsAndStableNodeIdentity) {
  auto project = Project();
  project.sceneObjects = SceneObjects();
  SaveReviewProject(manifest, project);
  const auto originalBytes = ReadText(manifest);
  EXPECT_NE(originalBytes.find("\"version\": 10"), std::string::npos);
  EXPECT_NE(originalBytes.find("\"sceneObjects\""), std::string::npos);
  EXPECT_NE(originalBytes.find("\"assets/étage.ifc\""), std::string::npos);
  EXPECT_NE(originalBytes.find("\"buffers/plant.bin\""), std::string::npos);
  EXPECT_EQ(originalBytes.find("original"), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).sceneObjects, project.sceneObjects);

  const auto moved = fixture / "moved";
  fs::rename(folder, moved);
  const auto movedManifest = moved / manifest.filename();
  const auto reopened = LoadReviewProject(movedManifest);
  for (auto &asset : project.sceneObjects.assets) {
    asset.path = moved / asset.path.lexically_relative(folder);
    EXPECT_EQ(FingerprintFileContent(asset.path), asset.fingerprint);
    for (const auto &entry : asset.dependencies)
      EXPECT_EQ(FingerprintFileContent(asset.path.parent_path() / entry.path), entry.fingerprint);
  }
  EXPECT_EQ(reopened.sceneObjects, project.sceneObjects);
  ASSERT_TRUE(reopened.selection);
  EXPECT_EQ(reopened.selection->sourceKey, "bim");
  auto edited = reopened;
  edited.sceneObjects.nodes.back().text += "\nInspect after the lift.";
  EXPECT_NE(FingerprintReviewProject(edited), FingerprintReviewProject(reopened));
  SaveReviewProject(movedManifest, reopened);
  EXPECT_EQ(ReadText(movedManifest), originalBytes);
}

TEST_F(ReviewProjectTest, AuthoredManifestVersionIsOnlyUsedForNonemptyContent) {
  ReviewProject project;
  project.sceneObjects = SceneObjects();
  SaveReviewProject(manifest, project);
  EXPECT_TRUE(LoadReviewProject(manifest).sources.empty());
  const auto authored = ReadText(manifest);
  EXPECT_NE(authored.find("\"version\": 10"), std::string::npos);
  EXPECT_EQ(authored.find("\"constructionSchedule\""), std::string::npos);
  EXPECT_EQ(authored.find("\"attachment\""), std::string::npos);

  auto older = authored;
  const auto version = older.find("\"version\": 10");
  ASSERT_NE(version, std::string::npos);
  older.replace(version + std::string_view("\"version\": ").size(), 2, "9");
  writeFileAtomically(manifest, older);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);

  project.sceneObjects = {};
  SaveReviewProject(manifest, project);
  const auto bare = ReadText(manifest);
  EXPECT_NE(bare.find("\"version\": 3"), std::string::npos);
  EXPECT_EQ(bare.find("\"sceneObjects\""), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).sceneObjects, ReviewSceneObjects{});
}

TEST_F(ReviewProjectTest, AttachmentsPreserveSourceIdentityAndPoseAcrossRelocation) {
  auto project = Project();
  auto &objects = project.sceneObjects;
  objects = SceneObjects();
  auto &note = objects.nodes.back();
  note.parent.reset();
  note.localTransform[12] = 0.125;
  note.attachment = ReviewSceneAttachment{
      .instance = 222, .sourceKey = "plant", .revision = ReviewSceneAssetRevision(objects.assets.front()),
      .occurrence = "scene:2/Occurrence[17] — Étage#Case",
      .fallbackWorld = {-1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 3, 0, 10.25, 2, -3, 1},
  };
  auto &image = objects.nodes[6];
  image.parent.reset();
  image.attachment = ReviewSceneAttachment{
      .sourceKey = "bim", .revision = ReviewProjectSourceRevision(project.sources[1]), .occurrence = "IFC:2kRT/#42",
  };
  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  EXPECT_NE(bytes.find("\"version\": 11"), std::string::npos);
  EXPECT_NE(bytes.find(note.attachment->occurrence), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).sceneObjects, objects);
  const auto changedPose = FingerprintReviewProject(project);
  note.attachment->fallbackWorld[12] += 1;
  EXPECT_NE(FingerprintReviewProject(project), changedPose);
  note.attachment->fallbackWorld[12] -= 1;

  auto incompatible = bytes;
  const auto version = incompatible.find("\"version\": 11");
  ASSERT_NE(version, std::string::npos);
  incompatible.replace(version + std::string_view("\"version\": ").size(), 2, "10");
  writeFileAtomically(manifest, incompatible);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  SaveReviewProject(manifest, project);

  const auto moved = fixture / "moved";
  fs::rename(folder, moved);
  const auto movedManifest = moved / manifest.filename();
  const auto reopened = LoadReviewProject(movedManifest);
  for (auto &asset : objects.assets) asset.path = moved / asset.path.lexically_relative(folder);
  EXPECT_EQ(reopened.sceneObjects, objects);
  EXPECT_EQ(ReviewSceneAssetRevision(reopened.sceneObjects.assets.front()), note.attachment->revision);
  EXPECT_EQ(ReviewProjectSourceRevision(reopened.sources[1]), image.attachment->revision);
  SaveReviewProject(movedManifest, reopened);
  EXPECT_EQ(ReadText(movedManifest), bytes);
}

TEST_F(ReviewProjectTest, AttachmentsRemainLoadableAfterRecordedTargetsChangeOrDisappear) {
  auto project = Project();
  auto &objects = project.sceneObjects;
  objects = SceneObjects();
  auto &note = objects.nodes.back();
  note.parent.reset();
  note.attachment = ReviewSceneAttachment{
      .instance = 222, .sourceKey = "plant", .revision = ReviewSceneAssetRevision(objects.assets.front()),
      .occurrence = "mesh/2[9]",
  };
  auto &sign = objects.nodes[5];
  sign.parent.reset();
  sign.attachment = ReviewSceneAttachment{
      .sourceKey = "bim", .revision = ReviewProjectSourceRevision(project.sources[1]), .occurrence = "#42",
  };
  const auto originalNote = note;
  const auto originalSign = sign;

  objects.assets.front().fingerprint = FingerprintFileContent(texture);
  EXPECT_NE(ReviewSceneAssetRevision(objects.assets.front()), note.attachment->revision);
  SaveReviewProject(manifest, project);
  EXPECT_EQ(LoadReviewProject(manifest).sceneObjects.nodes.back(), originalNote);

  objects.nodes[3].parent.reset();
  objects.nodes.erase(objects.nodes.begin() + 1);
  project.selection.reset();
  project.sources.pop_back();
  SaveReviewProject(manifest, project);
  const auto reopened = LoadReviewProject(manifest);
  EXPECT_EQ(reopened.sceneObjects, objects);
  EXPECT_EQ(reopened.sceneObjects.nodes.back(), originalNote);
  EXPECT_EQ(reopened.sceneObjects.nodes[4], originalSign);
}

TEST_F(ReviewProjectTest, RejectsInvalidAttachmentsAndCyclesWithoutReplacingTheProject) {
  auto project = Project();
  auto &objects = project.sceneObjects;
  objects = SceneObjects();
  objects.nodes.back().parent.reset();
  objects.nodes.back().attachment = ReviewSceneAttachment{
      .instance = 222, .sourceKey = "plant", .revision = ReviewSceneAssetRevision(objects.assets.front()),
      .occurrence = "mesh/2[9]",
  };
  SaveReviewProject(manifest, project);
  const auto previous = ReadText(manifest);
  const auto reject = [&](auto edit) {
    auto invalid = project;
    edit(invalid.sceneObjects, *invalid.sceneObjects.nodes.back().attachment);
    EXPECT_THROW(ValidateReviewSceneObjects(invalid.sceneObjects), std::invalid_argument);
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), previous);
  };
  reject([](auto &scene, auto &) { scene.nodes.back().parent = 777; });
  reject([](auto &scene, auto &attachment) { scene.nodes.front().attachment = attachment; });
  reject([](auto &scene, auto &) { scene.nodes[1].parent = scene.nodes.back().id; });
  reject([](auto &, auto &attachment) { attachment.instance = 0; });
  reject([](auto &, auto &attachment) { attachment.instance = 444; });
  reject([](auto &, auto &attachment) { attachment.sourceKey.clear(); });
  reject([](auto &, auto &attachment) { attachment.occurrence.push_back('\n'); });
  reject([](auto &, auto &attachment) { attachment.occurrence.assign(kMaxReviewSceneOccurrenceBytes + 1, 'a'); });
  reject([](auto &, auto &attachment) { attachment.revision.digest[0] = 'q'; });
  reject([](auto &, auto &attachment) { attachment.fallbackWorld[3] = 1; });
  reject([](auto &, auto &attachment) { attachment.fallbackWorld[5] = 0; });
}

TEST_F(ReviewProjectTest, AuthoredAssetRevisionUsesContentDependenciesAndImportSettings) {
  auto asset = SceneObjects().assets.front();
  asset.dependencies.push_back({"plant.png", FingerprintFileContent(texture)});
  const auto revision = ReviewSceneAssetRevision(asset);
  asset.id = "new-key";
  asset.path = fixture / "relinked" / "renamed.gltf";
  std::swap(asset.dependencies[0], asset.dependencies[1]);
  EXPECT_EQ(ReviewSceneAssetRevision(asset), revision);

  auto changed = asset;
  changed.fingerprint = FingerprintFileContent(bim);
  EXPECT_NE(ReviewSceneAssetRevision(changed), revision);
  changed = asset;
  changed.dependencies.front().fingerprint = FingerprintFileContent(bim);
  EXPECT_NE(ReviewSceneAssetRevision(changed), revision);
  changed = asset;
  changed.dependencies.front().path = "different/plant.png";
  EXPECT_NE(ReviewSceneAssetRevision(changed), revision);
  changed = asset;
  changed.metresPerSourceUnit = .001;
  EXPECT_NE(ReviewSceneAssetRevision(changed), revision);
  changed = asset;
  changed.gltfScene = 3;
  EXPECT_NE(ReviewSceneAssetRevision(changed), revision);
}

TEST_F(ReviewProjectTest, CameraLayoutAndAttachedVideoSurviveRelativeRelocation) {
  auto project = CameraProject();
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 12"), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).cameraLayout, project.cameraLayout);
  project.cameraLayout->tiles[1].holdLastFrameAtEnd = true;
  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  EXPECT_NE(bytes.find("\"version\": 14"), std::string::npos);
  EXPECT_NE(bytes.find("\"capturePolicy\": \"operatorUi\""), std::string::npos);
  EXPECT_NE(bytes.find("\"capturePolicy\": \"reviewOverlay\""), std::string::npos);
  EXPECT_NE(bytes.find("\"holdLastFrameAtEnd\": true"), std::string::npos);
  EXPECT_NE(bytes.find("\"recordings/session.json\""), std::string::npos);
  EXPECT_NE(bytes.find("\"north/000001.mp4\""), std::string::npos);
  EXPECT_EQ(bytes.find("original"), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).cameraLayout, project.cameraLayout);

  const auto moved = fixture / "moved";
  fs::rename(folder, moved);
  const auto movedManifest = moved / manifest.filename();
  const auto loaded = LoadReviewProject(movedManifest);
  const auto report = ValidateReviewProjectFile(movedManifest, true);
  EXPECT_TRUE(report.manifestValid()) << report.message;
  EXPECT_EQ(report.projectVersion, 14u);
  EXPECT_TRUE(report.inspected);
  EXPECT_EQ(ReadText(movedManifest), bytes);
  for (auto &asset : project.sceneObjects.assets) asset.path = moved / asset.path.lexically_relative(folder);
  EXPECT_EQ(loaded.cameraLayout, project.cameraLayout);
  EXPECT_EQ(loaded.sceneObjects, project.sceneObjects);
  const auto &session = loaded.sceneObjects.assets[3];
  EXPECT_EQ(FingerprintFileContent(session.path), session.fingerprint);
  for (const auto &entry : session.dependencies)
    EXPECT_EQ(FingerprintFileContent(session.path.parent_path() / entry.path), entry.fingerprint);
  EXPECT_EQ(loaded.sceneObjects.nodes.back().dimensions, (std::array<double, 2>{3.2, 1.8}));
  SaveReviewProject(movedManifest, loaded);
  EXPECT_EQ(ReadText(movedManifest), bytes);
  fs::remove(session.path);
  const auto unresolved = LoadReviewProject(movedManifest);
  EXPECT_EQ(unresolved.sceneObjects, loaded.sceneObjects);
  EXPECT_EQ(unresolved.cameraLayout, loaded.cameraLayout);
}

TEST_F(ReviewProjectTest, OnlyCameraContentUsesVersionTwelve) {
  ReviewProject project;
  project.cameraLayout = ReviewCameraLayout{
      .tiles = {{.id = 32, .source = ReviewCameraSource::Live, .robotId = "robot", .cameraId = "camera"}},
  };
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 12"), std::string::npos);
  EXPECT_EQ(ReadText(manifest).find("\"sceneObjects\""), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).cameraLayout, project.cameraLayout);

  project = CameraProject();
  project.cameraLayout.reset();
  auto &panel = project.sceneObjects.nodes.back();
  panel.asset = "operator-file";
  panel.video = ReviewSceneVideo{.positionNs = std::numeric_limits<int64_t>::max()};
  SaveReviewProject(manifest, project);
  const auto mediaOnly = ReadText(manifest);
  EXPECT_NE(mediaOnly.find("\"version\": 12"), std::string::npos);
  EXPECT_EQ(mediaOnly.find("\"cameraLayout\""), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).sceneObjects, project.sceneObjects);
  auto v11 = mediaOnly;
  const auto version = v11.find("\"version\": 12");
  ASSERT_NE(version, std::string::npos);
  v11.replace(version + std::string_view("\"version\": ").size(), 2, "11");
  writeFileAtomically(manifest, v11);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);

  project.sceneObjects.nodes.pop_back();
  project.sceneObjects.assets.resize(3);
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 10"), std::string::npos);
  EXPECT_EQ(ReadText(manifest).find("\"capturePolicy\""), std::string::npos);
}

TEST_F(ReviewProjectTest, RejectsInvalidCameraLayoutsAndVideoAssetsBeforePublish) {
  const auto project = CameraProject();
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  const auto reject = [&](auto edit) {
    auto invalid = project;
    edit(*invalid.cameraLayout, invalid.sceneObjects);
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), original);
  };
  reject([](auto &layout, auto &) { layout.tiles[1].id = layout.tiles.front().id; });
  reject([](auto &layout, auto &) { layout.tiles[1].id = 0; });
  reject([](auto &layout, auto &) { layout.tiles.resize(kMaxReviewCameraTiles + 1); });
  reject([](auto &layout, auto &) { layout.pinnedTile = 99999; });
  reject([](auto &layout, auto &) { layout.columns = 5; });
  reject([](auto &layout, auto &) { layout.sessionSpeed = std::numeric_limits<double>::quiet_NaN(); });
  reject([](auto &layout, auto &) { layout.tiles[1].speed = .124; });
  reject([](auto &layout, auto &) { layout.tiles[1].cameraId.clear(); });
  reject([](auto &layout, auto &) { layout.tiles[1].asset = "other-archive"; });
  reject([](auto &layout, auto &) { layout.sessionAsset = "operator-file"; });
  reject([](auto &layout, auto &) { layout.tiles[2].asset = "operator-file"; });
  reject([](auto &layout, auto &) { layout.tiles[2].cameraId = "rtsp://user:credential@camera/stream"; });
  reject([](auto &layout, auto &) { layout.tiles[2].positionNs = 1; });
  reject([](auto &layout, auto &) { layout.tiles[3].followSession = true; });
  reject([](auto &layout, auto &) { layout.tiles[0].holdLastFrameAtEnd = true; });
  reject([](auto &layout, auto &) { layout.tiles[3].holdLastFrameAtEnd = true; });
  reject([](auto &, auto &objects) { objects.nodes.back().video.reset(); });
  reject([](auto &, auto &objects) { objects.nodes.back().asset = "illustration"; });
  reject([](auto &, auto &objects) { objects.nodes.back().asset = "operator-file"; });
  reject([](auto &, auto &objects) { objects.assets[3].path.replace_filename("unrelated.json"); });
  reject([](auto &, auto &objects) { objects.assets[3].dependencies[0].path = "../outside.mp4"; });
  reject([](auto &, auto &objects) { objects.assets[3].dependencies[0].path = "C:/outside.mp4"; });
  reject([](auto &, auto &objects) { objects.assets[4].dependencies = objects.assets[3].dependencies; });
  reject([](auto &, auto &objects) { objects.assets[4].path = pathFromUtf8("rtsp://user:credential@camera/video.mp4"); });
}

TEST_F(ReviewProjectTest, RejectsUnknownCameraPolicyEndpointFieldsAndOutOfRangeWireTime) {
  SaveReviewProject(manifest, CameraProject());
  const auto original = ReadText(manifest);
  const auto reject = [&](std::string_view previous, std::string_view replacement) {
    auto modified = original;
    const auto offset = modified.find(previous);
    ASSERT_NE(offset, std::string::npos);
    modified.replace(offset, previous.size(), replacement);
    writeFileAtomically(manifest, modified);
    EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  };
  reject("\"operatorUi\"", "\"sensorGroundTruth\"");
  reject("\"reviewOverlay\"", "\"sensorGroundTruth\"");
  reject("\"source\": \"live\"", "\"source\": \"live\", \"url\": \"rtsp://user:credential@camera/stream\"");
  reject("-9223372036854775808", "9223372036854775808");
  reject("-9223372036854775808", "0.5");
}

TEST_F(ReviewProjectTest, CameraMediaAndCommittedDependenciesCannotBeOverwrittenBySave) {
  const auto project = CameraProject();
  const auto &session = project.sceneObjects.assets[3];
  const auto &standalone = project.sceneObjects.assets[4];
  std::vector files{session.path, standalone.path};
  for (const auto &entry : session.dependencies) files.push_back(session.path.parent_path() / entry.path);
  for (const auto &file : files) {
    const auto original = ReadText(file);
    EXPECT_THROW(SaveReviewProject(file, project), std::invalid_argument);
    EXPECT_EQ(ReadText(file), original);
  }
}

TEST_F(ReviewProjectTest, InvalidAuthoredContentCannotReplaceASavedProject) {
  ReviewProject project;
  project.sceneObjects = SceneObjects();
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  const auto reject = [&](auto edit) {
    auto invalid = project;
    edit(invalid.sceneObjects);
    EXPECT_THROW(ValidateReviewSceneObjects(invalid.sceneObjects), std::invalid_argument);
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), original);
  };
  reject([](auto &objects) { objects.assets[1].id = objects.assets[0].id; });
  reject([](auto &objects) { objects.nodes.front().asset = "illustration"; });
  reject([](auto &objects) { objects.nodes.front().parent = 222; });
  reject([](auto &objects) { objects.nodes.front().parent = 9999; });
  reject([](auto &objects) { objects.nodes[1].id = objects.nodes.front().id; });
  reject([](auto &objects) { objects.nodes[1].localTransform[0] = 0; });
  reject([](auto &objects) { objects.nodes[1].localTransform[3] = 1; });
  reject([](auto &objects) { objects.nodes[4].vertices[1] = objects.nodes[4].vertices[0]; });
  reject([](auto &objects) { objects.nodes[4].vertices[1][1] = std::numeric_limits<double>::quiet_NaN(); });
  reject([](auto &objects) { objects.nodes[5].dimensions[0] = 0; });
  reject([](auto &objects) { objects.nodes.back().text.push_back('\0'); });
  reject([](auto &objects) { objects.nodes.back().text.push_back(static_cast<char>(0xff)); });
  reject([](auto &objects) { objects.assets.back().width = 0; });
  reject([](auto &objects) { objects.assets.back().metresPerSourceUnit = 1.0; });

  auto malformed = original;
  const auto parent = malformed.find("\"parent\": 111");
  ASSERT_NE(parent, std::string::npos);
  malformed.replace(parent + std::string_view("\"parent\": ").size(), 3, "222");
  writeFileAtomically(manifest, malformed);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
}

TEST_F(ReviewProjectTest, AuthoredAssetAndDependencyTargetsCannotBeOverwritten) {
  ReviewProject project;
  project.sceneObjects = SceneObjects();
  EXPECT_THROW(SaveReviewProject(texture, project), std::invalid_argument);
  EXPECT_THROW(SaveReviewProject(dependency, project), std::invalid_argument);
  EXPECT_EQ(ReadText(texture), "texture payload");
  EXPECT_EQ(ReadText(dependency), "vertex payload");

  const auto alias = folder / "alias.vsrproject";
  std::error_code error;
  fs::create_hard_link(texture, alias, error);
  if (!error) {
    EXPECT_THROW(SaveReviewProject(alias, project), std::invalid_argument);
    EXPECT_EQ(ReadText(alias), "texture payload");
  }
}

ReviewExplosionView FastenerExplosion(const ReviewProjectSource &source) {
  const ReviewProjectSelection subassembly{.sourceKey = source.key,
      .fingerprint = ReviewProjectSourceRevision(source), .gltfSourceNode = 0u, .gltfScene = source.gltfScene};
  auto firstFastener = subassembly;
  firstFastener.gltfSourceNode = 7;
  firstFastener.gltfPrimitive = 0;
  firstFastener.gltfInstance = 0;
  auto secondFastener = firstFastener;
  secondFastener.gltfInstance = 1;
  return {.name = "Fastener layout", .amount = 0.625, .rules = {
      {.occurrence = subassembly, .direction = {0.0, 2.0, 0.0}, .distance = 0.125},
      {.occurrence = firstFastener, .direction = {1.0, -2.0, 3.0}, .distance = 0.03125},
      {.occurrence = secondFastener, .direction = {-1.0, 2.0, -3.0}, .distance = 0.0625}}};
}

TEST_F(ReviewProjectTest, NamedExplosionViewsTravelWithProjectWithoutRebinding) {
  auto project = Project();
  SaveReviewProject(manifest, project);
  EXPECT_TRUE(LoadReviewProject(manifest).explosionViews.empty());
  EXPECT_EQ(ReadText(manifest).find("\"explosionViews\""), std::string::npos);

  project.explosionViews = {FastenerExplosion(project.sources[0])};
  auto assembled = project.explosionViews.front();
  assembled.name = "Assembled layout";
  assembled.amount = 0.0;
  project.explosionViews.push_back(assembled);
  const auto fingerprint = FingerprintReviewProject(project);
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 7"), std::string::npos);
  EXPECT_NE(ReadText(manifest).find("\"assets/plant.gltf\""), std::string::npos);
  EXPECT_EQ(FingerprintReviewProject(LoadReviewProject(manifest)), fingerprint);
  auto edited = project;
  edited.explosionViews.front().amount = 0.5;
  EXPECT_NE(FingerprintReviewProject(edited), fingerprint);

  const auto moved = fixture / "moved";
  fs::rename(folder, moved);
  const auto movedManifest = moved / manifest.filename();
  auto reopened = LoadReviewProject(movedManifest);
  EXPECT_EQ(reopened.explosionViews, project.explosionViews);
  EXPECT_EQ(reopened.sources[0].path, moved / "assets" / primary.filename());
  EXPECT_EQ(reopened.explosionViews[0].rules[0].occurrence.fingerprint, ReviewProjectSourceRevision(reopened.sources[0]));

  writeFileAtomically(reopened.sources[0].path, "updated glTF source");
  reopened.sources[0].fingerprint = FingerprintFileContent(reopened.sources[0].path);
  SaveReviewProject(movedManifest, reopened);
  const auto relinked = LoadReviewProject(movedManifest);
  EXPECT_EQ(relinked.explosionViews, project.explosionViews);
  EXPECT_NE(relinked.explosionViews[0].rules[0].occurrence.fingerprint, ReviewProjectSourceRevision(relinked.sources[0]));
}

TEST_F(ReviewProjectTest, InvalidExplosionRulesCannotReplaceSavedProject) {
  auto project = Project();
  project.explosionViews = {FastenerExplosion(project.sources[0])};
  SaveReviewProject(manifest, project);
  const auto expected = ReadText(manifest);

  const auto rejectView = [&](auto edit) {
    auto invalid = project;
    edit(invalid.explosionViews.front());
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), expected);
  };
  rejectView([](auto &view) { view.name = " "; });
  rejectView([](auto &view) { view.name.resize(kMaxReviewExplosionViewNameBytes + 1, 'x'); });
  rejectView([](auto &view) { view.amount = 1.1; });
  rejectView([](auto &view) { view.amount = std::numeric_limits<double>::quiet_NaN(); });
  rejectView([](auto &view) { view.rules.front().direction = {}; });
  rejectView([](auto &view) { view.rules.front().direction[1] = std::numeric_limits<double>::infinity(); });
  rejectView([](auto &view) { view.rules.front().distance = -0.5; });
  rejectView([](auto &view) { view.rules.front().occurrence.sourceKey = "missing"; });
  rejectView([](auto &view) { view.rules.front().occurrence.sourceKey = "bim"; });
  rejectView([](auto &view) { view.rules.front().occurrence.gltfSourceNode.reset(); });
  rejectView([](auto &view) { view.rules.front().occurrence.gltfScene.reset(); });
  rejectView([](auto &view) { view.rules.front().occurrence.fingerprint.digest = "invalid"; });
  rejectView([](auto &view) {
    auto duplicate = view.rules.front();
    duplicate.occurrence.fingerprint.digest.assign(64, 'a');
    view.rules.push_back(std::move(duplicate));
  });
  rejectView([](auto &view) { view.rules.resize(kMaxReviewExplosionRulesPerView + 1); });

  project.explosionViews.push_back(project.explosionViews.front());
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  project.explosionViews.resize(kMaxReviewExplosionViews + 1);
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), expected);

  auto malformed = expected;
  constexpr std::string_view savedAmount = "\"amount\": 0.625";
  const auto amount = malformed.find(savedAmount);
  ASSERT_NE(amount, std::string::npos);
  malformed.replace(amount, savedAmount.size(), "\"amount\": 1.1");
  writeFileAtomically(manifest, malformed);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
}

TEST_F(ReviewProjectTest, ExplosionViewsHaveABoundedProjectRuleBudget) {
  auto project = Project();
  const auto occurrence = FastenerExplosion(project.sources[0]).rules.front().occurrence;
  auto remaining = kMaxReviewExplosionRules + 1;
  while (remaining > 0) {
    ReviewExplosionView view{.name = "Layout " + std::to_string(project.explosionViews.size()), .amount = 1.0};
    const auto count = std::min(remaining, kMaxReviewExplosionRulesPerView);
    for (uint32_t node = 0; node < count; ++node) {
      auto &rule = view.rules.emplace_back(ReviewExplosionRule{.occurrence = occurrence});
      rule.occurrence.gltfSourceNode = node;
    }
    project.explosionViews.push_back(std::move(view));
    remaining -= count;
  }
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_FALSE(fs::exists(manifest));
}

ReviewAssemblyParts FastenerParts(const ReviewProjectSource &source) {
  return {.sourceKey = source.key, .revision = ReviewProjectSourceRevision(source),
          .scene = source.gltfScene.value_or(0), .calloutsVisible = true,
          .mappings = {{3, "Boulon-Ø20"}, {5, "Boulon-Ø20"}, {9, "Raised head"}},
          .itemNumbers = {{"part:Boulon-Ø20", 21}, {"part:Raised head", 4},
                          {"occurrence:10/instance:2", 87}}};
}

TEST_F(ReviewProjectTest, PartsListsRoundTripPerSourceSceneAndStayOnTheirRecordedRevision) {
  auto project = Project();
  project.explosionViews = {FastenerExplosion(project.sources.front())};
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 7"), std::string::npos);
  EXPECT_EQ(ReadText(manifest).find("\"assemblyParts\""), std::string::npos);
  EXPECT_TRUE(LoadReviewProject(manifest).assemblyParts.empty());

  auto secondScene = FastenerParts(project.sources.front());
  secondScene.scene = 12;
  secondScene.calloutsVisible = false;
  secondScene.mappings[0].partId = "Secondary scheme";
  project.assemblyParts = {FastenerParts(project.sources.front()), secondScene};
  const auto fingerprint = FingerprintReviewProject(project);
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 8"), std::string::npos);
  auto reopened = LoadReviewProject(manifest);
  EXPECT_EQ(reopened.assemblyParts, project.assemblyParts);
  EXPECT_EQ(reopened.explosionViews, project.explosionViews);
  EXPECT_EQ(FingerprintReviewProject(reopened), fingerprint);

  reopened.assemblyParts[0].calloutsVisible = false;
  EXPECT_NE(FingerprintReviewProject(reopened), fingerprint);
  reopened.assemblyParts[0].calloutsVisible = true;

  writeFileAtomically(dependency, "new vertex payload");
  reopened.sources[0].dependencies[0].fingerprint = FingerprintFileContent(dependency);
  SaveReviewProject(manifest, reopened);
  const auto relinked = LoadReviewProject(manifest);
  EXPECT_EQ(relinked.assemblyParts, project.assemblyParts);
  EXPECT_NE(relinked.assemblyParts[0].revision, ReviewProjectSourceRevision(relinked.sources[0]));
}

TEST_F(ReviewProjectTest, InvalidPartsListsCannotPublishOrReopen) {
  auto project = Project();
  project.assemblyParts = {FastenerParts(project.sources.front())};
  SaveReviewProject(manifest, project);
  const auto saved = ReadText(manifest);

  const auto rejectScope = [&](auto edit) {
    auto invalid = project;
    edit(invalid.assemblyParts.front());
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), saved);
  };
  rejectScope([](auto &scope) { scope.sourceKey = "bim"; });
  rejectScope([](auto &scope) { scope.sourceKey = "missing"; });
  rejectScope([](auto &scope) { scope.revision.digest[0] = 'G'; });
  rejectScope([](auto &scope) { scope.mappings[1].mesh = scope.mappings.front().mesh; });
  rejectScope([](auto &scope) { scope.mappings[0].partId = " "; });
  rejectScope([](auto &scope) { scope.mappings[0].partId.resize(kMaxReviewAssemblyPartIdBytes + 1, 'x'); });
  rejectScope([](auto &scope) { scope.itemNumbers[0].key = "part:\nBad"; });
  rejectScope([](auto &scope) { scope.itemNumbers[0].key.resize(kMaxReviewAssemblyItemKeyBytes + 1, 'x'); });
  rejectScope([](auto &scope) { scope.itemNumbers[1].key = scope.itemNumbers.front().key; });
  rejectScope([](auto &scope) { scope.itemNumbers[1].itemNumber = scope.itemNumbers.front().itemNumber; });
  rejectScope([](auto &scope) { scope.itemNumbers[0].itemNumber = 0; });

  auto duplicate = project.assemblyParts.front();
  duplicate.revision = FingerprintFileContent(dependency);
  project.assemblyParts.push_back(std::move(duplicate));
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), saved);

  const auto rejectJson = [&](std::string_view token, std::string_view replacement) {
    auto malformed = saved;
    const auto position = malformed.find(token);
    ASSERT_NE(position, std::string::npos);
    malformed.replace(position, token.size(), replacement);
    writeFileAtomically(manifest, malformed);
    EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  };
  rejectJson("\"calloutsVisible\": true", "\"calloutsVisible\": 1");
  rejectJson("\"itemNumber\": 21", "\"itemNumber\": 4");
  rejectJson("\"mesh\": 3", "\"mesh\": -1");
  rejectJson("\"version\": 8", "\"version\": 7");
}

TEST_F(ReviewProjectTest, PartsListBudgetsCoverAllSavedScenes) {
  auto project = Project();
  project.assemblyParts = {FastenerParts(project.sources.front())};
  project.assemblyParts.resize(kMaxReviewAssemblyPartsScopes + 1);
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);

  project.assemblyParts = {FastenerParts(project.sources.front()), FastenerParts(project.sources.front())};
  auto &first = project.assemblyParts[0];
  auto &second = project.assemblyParts[1];
  second.scene = first.scene + 1;
  first.mappings.clear();
  first.mappings.reserve(kMaxReviewAssemblyPartMappings);
  for (uint32_t mesh = 0; mesh < kMaxReviewAssemblyPartMappings; ++mesh)
    first.mappings.push_back({mesh, "Shared mapped part"});
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);

  first.mappings.clear();
  first.itemNumbers.clear();
  first.itemNumbers.reserve(kMaxReviewAssemblyItemNumbers);
  for (uint32_t item = 1; item <= kMaxReviewAssemblyItemNumbers; ++item)
    first.itemNumbers.push_back({"occurrence:" + std::to_string(item), item});
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_FALSE(fs::exists(manifest));
}

BimConstructionSchedule ConstructionSchedule(const ReviewProjectSource &source) {
  const auto date = ParseBimScheduleDate;
  const BimScheduleBinding column{"2kRTs98J1DoyIGseRfnQys", "architecture"};
  const BimScheduleBinding temporary{"0BBBBBBBBBBBBBBBBBBBBB", "temporary"};
  return {.sourceKey = source.key, .sourceRevision = ReviewProjectSourceRevision(source),
          .tasks = {
              {.id = "Install column", .action = BimTaskAction::Install,
               .plannedStart = date("2028-02-29"), .plannedFinish = date("2028-03-03"),
               .actualStart = date("2028-03-01"), .actualFinish = date("2028-03-04"), .bindings = {column}},
              {.id = "Remove column", .action = BimTaskAction::Remove,
               .plannedStart = date("2028-03-02"), .plannedFinish = date("2028-03-07"),
               .actualFinish = date("2028-03-09"), .bindings = {column}},
              {.id = "Temporary access", .action = BimTaskAction::Temporary,
               .plannedStart = date("2028-03-02"), .plannedFinish = date("2028-03-05"), .bindings = {temporary}},
          },
          .date = date("2028-02-28"), .track = BimScheduleTrack::Actual, .enabled = true};
}

TEST_F(ReviewProjectTest, ConstructionScheduleRoundTripsTimelineAndKeepsItsOriginalIfcRevision) {
  auto project = Project();
  project.explosionViews = {FastenerExplosion(project.sources.front())};
  project.assemblyParts = {FastenerParts(project.sources.front())};
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 8"), std::string::npos);
  EXPECT_EQ(ReadText(manifest).find("\"constructionSchedule\""), std::string::npos);
  EXPECT_FALSE(LoadReviewProject(manifest).constructionSchedule);

  project.constructionSchedule = ConstructionSchedule(project.sources[1]);
  const auto fingerprint = FingerprintReviewProject(project);
  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  EXPECT_NE(bytes.find("\"version\": 9"), std::string::npos);
  EXPECT_NE(bytes.find("\"date\": \"2028-02-28\""), std::string::npos);
  EXPECT_NE(bytes.find("\"plannedStart\": \"2028-02-29\""), std::string::npos);
  EXPECT_NE(bytes.find("\"actualStart\": null"), std::string::npos);
  EXPECT_NE(bytes.find("\"actualFinish\": null"), std::string::npos);
  auto reopened = LoadReviewProject(manifest);
  ASSERT_EQ(reopened.constructionSchedule, project.constructionSchedule);
  EXPECT_EQ(reopened.assemblyParts, project.assemblyParts);
  EXPECT_EQ(reopened.explosionViews, project.explosionViews);
  EXPECT_EQ(FingerprintReviewProject(reopened), fingerprint);

  auto edited = reopened;
  edited.constructionSchedule->date = ParseBimScheduleDate("2028-04-01");
  edited.constructionSchedule->track = BimScheduleTrack::Planned;
  edited.constructionSchedule->enabled = false;
  EXPECT_NE(FingerprintReviewProject(edited), fingerprint);
  SaveReviewProject(manifest, edited);
  EXPECT_EQ(LoadReviewProject(manifest).constructionSchedule, edited.constructionSchedule);

  writeFileAtomically(bim, "revised IFC");
  reopened.sources[1].fingerprint = FingerprintFileContent(bim);
  SaveReviewProject(manifest, reopened);
  const auto relinked = LoadReviewProject(manifest);
  ASSERT_EQ(relinked.constructionSchedule, project.constructionSchedule);
  EXPECT_NE(relinked.constructionSchedule->sourceRevision, ReviewProjectSourceRevision(relinked.sources[1]));
}

TEST_F(ReviewProjectTest, RejectsInvalidConstructionSchedulesBeforePublishingAndWhenOpening) {
  auto project = Project();
  project.constructionSchedule = ConstructionSchedule(project.sources[1]);
  SaveReviewProject(manifest, project);
  const auto saved = ReadText(manifest);
  const auto rejectSchedule = [&](auto edit) {
    auto invalid = project;
    edit(*invalid.constructionSchedule);
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), saved);
  };
  rejectSchedule([](auto &schedule) { schedule.sourceKey = "primary"; });
  rejectSchedule([](auto &schedule) { schedule.sourceKey = "absent"; });
  rejectSchedule([](auto &schedule) { schedule.sourceRevision.digest = "invalid"; });
  rejectSchedule([](auto &schedule) { schedule.date = std::numeric_limits<int32_t>::max(); });
  rejectSchedule([](auto &schedule) { schedule.track = static_cast<BimScheduleTrack>(9); });
  rejectSchedule([](auto &schedule) { schedule.tasks.push_back(schedule.tasks.front()); });
  rejectSchedule([](auto &schedule) {
    auto &task = schedule.tasks.front();
    task.actualFinish = *task.actualStart - 1;
  });
  rejectSchedule([](auto &schedule) {
    auto &task = schedule.tasks.front();
    task.bindings.push_back(task.bindings.front());
  });
  rejectSchedule([](auto &schedule) { schedule.tasks.front().bindings.resize(kMaxBimScheduleBindingsPerTask + 1); });
  rejectSchedule([](auto &schedule) { schedule.tasks.resize(kMaxBimScheduleTasks + 1); });

  const auto rejectJson = [&](std::string_view token, std::string_view replacement) {
    auto malformed = saved;
    const auto position = malformed.find(token);
    ASSERT_NE(position, std::string::npos);
    malformed.replace(position, token.size(), replacement);
    writeFileAtomically(manifest, malformed);
    EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  };
  rejectJson("\"date\": \"2028-02-28\"", "\"date\": \"2027-02-29\"");
  rejectJson("\"actualStart\": null", "\"actualStart\": 123");
  rejectJson("\"track\": \"actual\"", "\"track\": \"other\"");
  rejectJson("\"action\": \"install\"", "\"action\": \"other\"");
  rejectJson("\"enabled\": true", "\"enabled\": 1");
  rejectJson("\"version\": 9", "\"version\": 8");
}

TEST_F(ReviewProjectTest, CoordinationHistoryKeepsWitnessesReviewAndInputRevisions) {
  auto project = Project();
  const auto original = FingerprintReviewProject(project);
  const auto revision = ReviewProjectSourceRevision(project.sources[1]);
  const BimCoordinationOccurrence wall{"bim", "#40", "wall"}, pipe{"bim", "#60", "pipe"};
  auto &check = CreateBimCoordinationCheck(project.coordinationChecks, "Pipe clearance",
      {.first = {.category = "Wall", .sourceKeys = {"bim"}}, .second = {.members = {pipe}},
       .minimumClearanceMeters = 0.1, .toleranceMeters = 1e-6});
  EXPECT_NE(FingerprintReviewProject(project), original);
  EXPECT_THROW((void)ExportBimCoordinationJson(check), std::invalid_argument);
  BimCoordinationRun run{.sources = {{"bim", revision, std::string(64, 'b')}},
      .first = {wall}, .second = {pipe},
      .hits = {{.pair = {wall, pipe}, .clearanceMeters = .05, .relation = "Gap",
                .position = {2, 3, 4.025}, .firstPoint = {2, 3, 4}, .secondPoint = {2, 3, 4.05}}},
      .checkedPairs = 1};
  RecordBimCoordinationRun(check, run);
  ASSERT_EQ(check.findings.size(), 1u);
  auto &finding = check.findings.front();
  const auto beforeReview = FingerprintReviewProject(project);
  ReviewBimCoordinationFinding(finding, BimCoordinationDisposition::InReview, "Check access");
  ReviewBimCoordinationFinding(finding, BimCoordinationDisposition::Accepted, "Étage 2\nAccess verified.");
  finding.topicGuid = "3b04d873-f4a6-42ea-8058-6ab5cab7dbc3";
  EXPECT_NE(FingerprintReviewProject(project), beforeReview);
  SaveReviewProject(manifest, project);
  const auto saved = FingerprintReviewProject(project);
  auto reopened = LoadReviewProject(manifest);
  EXPECT_EQ(FingerprintReviewProject(reopened), saved);
  ASSERT_EQ(reopened.coordinationChecks, project.coordinationChecks);
  const auto inspect = [&](ReviewProjectLocalStatus expected) {
    const auto report = ValidateReviewProjectFile(manifest, true);
    ASSERT_TRUE(report.manifestValid()) << report.message;
    EXPECT_EQ(report.projectVersion, 16u);
    const auto input = std::ranges::find(report.checks, "/coordinationChecks/0/latest/sources/0",
                                         &ReviewProjectLocalCheck::pointer);
    ASSERT_NE(input, report.checks.end());
    EXPECT_EQ(input->status, expected);
  };
  inspect(ReviewProjectLocalStatus::Identical);
  writeFileAtomically(bim, "updated input");
  reopened.sources[1].fingerprint = FingerprintFileContent(bim);
  SaveReviewProject(manifest, reopened);
  inspect(ReviewProjectLocalStatus::Changed);
  run.sources[0].fingerprint = ReviewProjectSourceRevision(reopened.sources[1]);
  auto &rerun = reopened.coordinationChecks.front();
  RecordBimCoordinationRun(rerun, run);
  ASSERT_EQ(rerun.findings.size(), 1u);
  EXPECT_TRUE(rerun.findings.front().needsReview);
  EXPECT_EQ(rerun.findings.front().lifecycle, BimCoordinationLifecycle::Persistent);
  EXPECT_EQ(rerun.findings.front().reviews, finding.reviews);
  EXPECT_EQ(rerun.findings.front().topicGuid, finding.topicGuid);
  const auto path = fixture / "coordination.json";
  const auto report = ExportBimCoordinationJson(rerun);
  SaveBimCoordinationReport(path, rerun);
  EXPECT_THROW(SaveBimCoordinationReport(path, check), std::runtime_error);
  EXPECT_THROW(SaveBimCoordinationReport(manifest, check), std::invalid_argument);
  EXPECT_EQ(ReadText(path), report);
  EXPECT_NE(report.find("\"persistent\": 1"), std::string::npos);
  EXPECT_NE(report.find("\"needsReview\": 1"), std::string::npos);
  EXPECT_NE(report.find(revision.digest), std::string::npos);
  EXPECT_NE(report.find(run.sources[0].fingerprint.digest), std::string::npos);
  EXPECT_NE(report.find(finding.topicGuid), std::string::npos);
  reopened.selection.reset();
  reopened.sources.pop_back();
  SaveReviewProject(manifest, reopened);
  inspect(ReviewProjectLocalStatus::Unresolved);
  EXPECT_EQ(LoadReviewProject(manifest).coordinationChecks, reopened.coordinationChecks);
  reopened.coordinationChecks.clear();
  SaveReviewProject(manifest, reopened);
  EXPECT_EQ(ValidateReviewProjectFile(manifest).projectVersion, 3u);
}

TEST_F(ReviewProjectTest, CoordinationSchemaRejectsAmbiguousDefinitionsAndInvalidRunFields) {
  auto project = Project();
  auto &check = CreateBimCoordinationCheck(project.coordinationChecks, "Clashes",
      {.first = {.category = "Wall", .sourceKeys = {"bim"}},
       .second = {.category = "Pipe", .sourceKeys = {"bim"}}});
  RecordBimCoordinationRun(check, {.cancelled = true});
  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  project.coordinationChecks.push_back(check);
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), bytes);
  const auto reject = [&](std::string_view token, std::string_view replacement) {
    auto invalid = bytes;
    const auto offset = invalid.find(token);
    ASSERT_NE(offset, std::string::npos);
    invalid.replace(offset, token.size(), replacement);
    writeFileAtomically(manifest, invalid);
    const auto report = ValidateReviewProjectFile(manifest);
    EXPECT_FALSE(report.manifestValid());
    EXPECT_EQ(report.pointer, "/coordinationChecks");
  };
  reject("\"algorithm\": \"hardClash\"", "\"algorithm\": \"minimumClearance\"");
  reject("\"toleranceMeters\": 0.0", "\"toleranceMeters\": true");
  reject("\"checkedPairs\": 0", "\"checkedPairs\": -1");
  reject("\"cancelled\": true", "\"cancelled\": 1");
  reject("\"revision\": 1", "\"revision\": 1.5");
  reject("\"findings\": []", "\"findings\": null");
  reject("\"latest\":", "\"unknown\":");
}

TEST_F(ReviewProjectTest, TakeoffReopensDefinitionAndFlagsChangedOrRemovedIfcInputs) {
  auto project = Project();
  const auto original = FingerprintReviewProject(project);
  const auto revision = ReviewProjectSourceRevision(project.sources[1]);
  const BimTakeoffDefinition definition{
      .set = "Qto_WallBaseQuantities", .name = "NetVolume", .kind = BimQuantityKind::Volume,
      .grouping = BimTakeoffGrouping::Storey, .filter = "wall", .selected = {{"bim", "#40", "wall-1"}}};
  const std::array sources{BimTakeoffSource{
      .revision = {"bim", revision},
      .products = {{.sourceId = "#40", .guid = "wall-1", .ifcClass = "IfcWall", .storey = "Level 1",
                    .quantities = {{.set = definition.set, .name = definition.name, .kind = definition.kind,
                                    .canonicalValue = 2.0}}}}}};
  project.takeoff = ComputeBimTakeoff(definition, sources).record;
  const auto saved = FingerprintReviewProject(project);
  EXPECT_NE(saved, original);
  SaveReviewProject(manifest, project);
  EXPECT_EQ(ValidateReviewProjectFile(manifest).projectVersion, 15u);
  auto reopened = LoadReviewProject(manifest);
  ASSERT_EQ(reopened.takeoff, project.takeoff);
  EXPECT_EQ(FingerprintReviewProject(reopened), saved);
  const auto result = ComputeBimTakeoff(reopened.takeoff->definition, sources, &*reopened.takeoff);
  EXPECT_EQ(result.record, *reopened.takeoff);
  EXPECT_DOUBLE_EQ(result.total, 2.0);
  reopened.takeoff->definition.name = "GrossVolume";
  EXPECT_NE(FingerprintReviewProject(reopened), saved);

  writeFileAtomically(bim, "changed IFC bytes");
  project.sources[1].fingerprint = FingerprintFileContent(bim);
  SaveReviewProject(manifest, project);
  reopened = LoadReviewProject(manifest);
  ASSERT_EQ(reopened.takeoff, project.takeoff);
  const std::array replacements{BimTakeoffRevision{"bim", ReviewProjectSourceRevision(reopened.sources[1])}};
  EXPECT_TRUE(BimTakeoffStale(*reopened.takeoff, replacements));

  reopened.selection.reset();
  reopened.sources.pop_back();
  SaveReviewProject(manifest, reopened);
  ASSERT_EQ(LoadReviewProject(manifest).takeoff, project.takeoff);
  const auto removed = ComputeBimTakeoff(definition, {}, &*reopened.takeoff);
  EXPECT_EQ(removed.coverage.unresolved, 1u);
  EXPECT_TRUE(removed.record.revisions.empty());
  reopened.takeoff = removed.record;
  SaveReviewProject(manifest, reopened);
  EXPECT_EQ(LoadReviewProject(manifest).takeoff, reopened.takeoff);
  reopened.takeoff.reset();
  SaveReviewProject(manifest, reopened);
  EXPECT_EQ(ValidateReviewProjectFile(manifest).projectVersion, 3u);
  EXPECT_FALSE(LoadReviewProject(manifest).takeoff);
}

TEST_F(ReviewProjectTest, RejectsInvalidTakeoffBeforeReplacingTheSavedProject) {
  auto project = Project();
  SaveReviewProject(manifest, project);
  const auto saved = ReadText(manifest);
  const BimTakeoffRecord record{
      .definition = {.set = "BaseQuantities", .name = "Height"},
      .revisions = {{"bim", ReviewProjectSourceRevision(project.sources[1])}},
      .occurrences = {{"bim", "#42", ""}}};
  const auto reject = [&](auto edit) {
    project.takeoff = record;
    edit(*project.takeoff);
    EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), saved);
  };
  reject([](auto &r) { r.definition.name.clear(); });
  reject([](auto &r) { r.definition.grouping = static_cast<BimTakeoffGrouping>(99); });
  reject([](auto &r) { r.revisions.push_back(r.revisions.front()); });
  reject([](auto &r) { r.revisions[0].fingerprint.digest = "bad"; });
  reject([](auto &r) { r.occurrences[0].sourceKey = "unknown"; });
  reject([](auto &r) { r.occurrences[0].sourceId = "#"; });
  reject([](auto &r) { r.occurrences.push_back(r.occurrences.front()); });
  reject([](auto &r) { r.occurrences.push_back({"bim", "#42", "other-guid"}); });
}

ReviewMeasurementAnchor GeometryAnchor(const ReviewProjectSource &source, double scale, double x) {
  ReviewMeasurementAnchorSource witness{
      .object = {.sourceKey = source.key, .fingerprint = ReviewProjectSourceRevision(source)},
      .triangle = 37,
      .localFace = {{{0, 0, 0}, {4, 0, 0}, {0, 4, 0}}},
      .barycentric = {0.5, 0.25, 0.25},
  };
  if (source.kind == ReviewProjectSourceKind::PrimaryGltf) {
    witness.object.gltfSourceNode = 12;
    witness.object.gltfPrimitive = 3;
    witness.object.gltfInstance = 5;
    witness.object.gltfScene = source.gltfScene;
  } else {
    witness.object.ifcGuid = "2kRTs98J1DoyIGseRfnQys";
    witness.object.ifcSourceId = "#737";
    witness.ifcSourceElement = 5;
  }
  return {.worldPosition = {x, 1.25, -8.5}, .fromGeometry = true, .snapKind = ReviewMeasurementSnapKind::FaceInterior,
          .occurrenceLabel = "North frame", .metersPerRendererUnit = scale,
          .source = std::move(witness), .status = ReviewMeasurementStatus::Verified};
}

ReviewMeasurement VerifiedRuler(const ReviewProjectSource &source, uint32_t id, double scale) {
  return {.id = id, .name = "Clear span", .canonicalUnit = ReviewMeasurementCanonicalUnit::Meters,
          .canonicalValue = 2.0, .horizontalDistance = 2.0, .elevationDelta = 0.0,
          .calibrationStatus = ReviewMeasurementCalibrationStatus::Known, .metersPerRendererUnit = scale,
          .anchors = {GeometryAnchor(source, scale, 4.0), GeometryAnchor(source, scale, 4.0 + 2.0 / scale)},
          .status = ReviewMeasurementStatus::Verified};
}

TEST_F(ReviewProjectTest, InspectionEvidencePreservesExplicitClockAndRevisionAcrossRelocation) {
  auto project = CameraProject();
  project.cameraLayout.reset();
  auto session = project.sceneObjects.assets[3];
  const auto revision = ReviewSceneAssetRevision(session);
  project.sceneObjects = {.assets = {std::move(session)}};
  project.measurements = {VerifiedRuler(project.sources[0], 81, 1.0), VerifiedRuler(project.sources[1], 97, .001)};
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  EXPECT_NE(original.find("\"version\": 12"), std::string::npos);
  EXPECT_EQ(original.find("\"inspectionEvidence\""), std::string::npos);
  EXPECT_TRUE(LoadReviewProject(manifest).inspectionEvidence.empty());

  project.inspectionEvidence = {
      {.measurementId = 97, .sessionAsset = "recorded-run", .revision = revision,
       .robotId = "robot-01", .cameraId = "Caméra Nord", .timeNs = 9'007'199'254'740'993LL, .sessionTime = true},
      {.measurementId = 81, .sessionAsset = "recorded-run", .revision = revision,
       .robotId = "robot-01", .cameraId = "second", .timeNs = 0},
  };
  SaveReviewProject(manifest, project);
  const auto linked = ReadText(manifest);
  EXPECT_NE(linked.find("\"version\": 13"), std::string::npos);
  EXPECT_EQ(linked.find("\"cameraLayout\""), std::string::npos);
  EXPECT_EQ(LoadReviewProject(manifest).inspectionEvidence, project.inspectionEvidence);
  auto withEndedTile = project;
  withEndedTile.cameraLayout = ReviewCameraLayout{
      .tiles = {{.id = 1, .source = ReviewCameraSource::Archive, .asset = "recorded-run", .robotId = "robot-01",
                 .cameraId = "second", .positionNs = 42, .holdLastFrameAtEnd = true}},
      .sessionAsset = "recorded-run"};
  const auto endedManifest = folder / "ended-archive.vsrproject";
  SaveReviewProject(endedManifest, withEndedTile);
  const auto endedProject = LoadReviewProject(endedManifest);
  EXPECT_NE(ReadText(endedManifest).find("\"version\": 14"), std::string::npos);
  EXPECT_EQ(endedProject.cameraLayout, withEndedTile.cameraLayout);
  EXPECT_EQ(endedProject.inspectionEvidence, project.inspectionEvidence);
  auto cleared = project;
  cleared.inspectionEvidence.clear();
  SaveReviewProject(manifest, cleared);
  EXPECT_EQ(ReadText(manifest), original);

  // Replacing an archive keeps the previous observation available for review as stale evidence.
  auto &asset = project.sceneObjects.assets.front();
  writeFileAtomically(asset.path, "new camera session revision");
  asset.fingerprint = FingerprintFileContent(asset.path);
  EXPECT_NE(ReviewSceneAssetRevision(asset), revision);
  SaveReviewProject(manifest, project);
  const auto staleBytes = ReadText(manifest);
  const auto moved = fixture / "moved";
  fs::rename(folder, moved);
  const auto movedManifest = moved / manifest.filename();
  const auto loaded = LoadReviewProject(movedManifest);
  EXPECT_EQ(loaded.inspectionEvidence, project.inspectionEvidence);
  EXPECT_EQ(loaded.sceneObjects.assets.front().path, moved / "recordings" / "session.json");
  EXPECT_NE(ReviewSceneAssetRevision(loaded.sceneObjects.assets.front()), loaded.inspectionEvidence.front().revision);
  const auto report = ValidateReviewProjectFile(movedManifest, true);
  ASSERT_TRUE(report.manifestValid()) << report.message;
  const auto stale = std::ranges::find(report.checks, "/inspectionEvidence/0", &ReviewProjectLocalCheck::pointer);
  ASSERT_NE(stale, report.checks.end());
  EXPECT_EQ(stale->status, ReviewProjectLocalStatus::Changed);
  SaveReviewProject(movedManifest, loaded);
  EXPECT_EQ(ReadText(movedManifest), staleBytes);
}

TEST_F(ReviewProjectTest, RejectsInvalidInspectionEvidenceBeforeReplacingAProject) {
  auto project = CameraProject();
  project.measurements = {VerifiedRuler(project.sources[0], 81, 1.0), VerifiedRuler(project.sources[1], 97, .001)};
  project.inspectionEvidence = {{.measurementId = 81, .sessionAsset = "recorded-run",
      .revision = ReviewSceneAssetRevision(project.sceneObjects.assets[3]),
      .robotId = "robot-01", .cameraId = "Caméra Nord", .timeNs = 120'000'000, .sessionTime = true}};
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  const auto reject = [&](auto edit) {
    auto invalid = project;
    edit(invalid);
    EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
    EXPECT_EQ(ReadText(manifest), original);
  };
  reject([](auto &value) { value.inspectionEvidence.push_back(value.inspectionEvidence.front()); });
  reject([](auto &value) { value.inspectionEvidence.front().measurementId = 0; });
  reject([](auto &value) { value.inspectionEvidence.front().measurementId = 99; });
  reject([](auto &value) { value.inspectionEvidence.front().sessionAsset = "operator-file"; });
  reject([](auto &value) { value.inspectionEvidence.front().sessionAsset = "unknown-session"; });
  reject([](auto &value) { value.inspectionEvidence.front().revision.digest.front() = 'X'; });
  reject([](auto &value) { value.inspectionEvidence.front().timeNs = -1; });
  reject([](auto &value) { value.inspectionEvidence.front().robotId.push_back('\n'); });
  reject([](auto &value) { value.inspectionEvidence.front().cameraId.clear(); });
  reject([](auto &value) { value.inspectionEvidence.front().cameraId.assign(129, 'x'); });

  const auto rejectWire = [&](std::string_view previous, std::string_view replacement) {
    auto modified = original;
    const auto offset = modified.find(previous);
    ASSERT_NE(offset, std::string::npos);
    modified.replace(offset, previous.size(), replacement);
    writeFileAtomically(manifest, modified);
    EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  };
  rejectWire("\"version\": 13", "\"version\": 12");
  rejectWire("\"inspectionEvidence\"", "\"cameraEvidence\"");
  rejectWire("\"timeNs\": 120000000", "\"timeNs\": 1.5");
  rejectWire("\"timeNs\": 120000000", "\"timeNs\": 9223372036854775808");
  rejectWire("\"sessionTime\": true", "\"frameUpload\": true");
  const auto first = original.find("\"inspectionEvidence\": [");
  ASSERT_NE(first, std::string::npos);
  const auto last = original.find("\n  ],", first);
  ASSERT_NE(last, std::string::npos);
  rejectWire(std::string_view(original).substr(first, last + 4 - first), "\"inspectionEvidence\": []");
}

TEST_F(ReviewProjectTest, OpensVersionOneAsAProjectWithoutMeasurements) {
  SaveReviewProject(manifest, Project());
  auto legacy = ReadText(manifest);
  constexpr std::string_view measurements = "  \"measurements\": [],\n";
  const auto field = legacy.find(measurements);
  ASSERT_NE(field, std::string::npos);
  legacy.erase(field, measurements.size());
  const auto version = legacy.find("\"version\": 3");
  ASSERT_NE(version, std::string::npos);
  legacy[version + std::string_view("\"version\": ").size()] = '1';
  writeFileAtomically(manifest, legacy);
  const auto loaded = LoadReviewProject(manifest);
  EXPECT_EQ(loaded.sources.size(), 2u);
  EXPECT_TRUE(loaded.measurements.empty());
}

TEST_F(ReviewProjectTest, PreservesTwoMeterIfcAndGltfAnchorsAndPreciseChainAcrossMove) {
  auto project = Project();
  project.measurements.push_back(VerifiedRuler(project.sources[1], 32, 0.001));
  project.measurements.push_back(VerifiedRuler(project.sources[0], 33, 1.0));
  auto chain = VerifiedRuler(project.sources[0], 41, 1.0);
  chain.kind = ReviewMeasurementKind::Chained;
  chain.visible = false;
  chain.displayUnit = ReviewMeasurementDisplayUnit::Millimeters;
  chain.canonicalValue = std::nextafter(2.0, 3.0);
  chain.anchors.push_back({.worldPosition = {9.25, 3.5, -8}, .status = ReviewMeasurementStatus::Verified});
  project.measurements.push_back(chain);
  SaveReviewProject(manifest, project);

  const auto moved = fixture / "review-moved";
  fs::rename(folder, moved);
  const auto reopened = LoadReviewProject(moved / manifest.filename());
  ASSERT_EQ(reopened.measurements.size(), 3u);
  for (size_t i = 0; i < 2; ++i) {
    const auto &ruler = reopened.measurements[i];
    EXPECT_EQ(ruler.canonicalValue, 2.0);
    EXPECT_EQ(ruler.canonicalUnit, ReviewMeasurementCanonicalUnit::Meters);
    EXPECT_EQ(ruler.status, ReviewMeasurementStatus::Verified);
    ASSERT_EQ(ruler.anchors.size(), 2u);
    EXPECT_EQ(ruler.anchors[1].worldPosition, project.measurements[i].anchors[1].worldPosition);
    ASSERT_TRUE(ruler.anchors[1].source);
    EXPECT_EQ(ruler.anchors[1].source->triangle, 37u);
    EXPECT_EQ(ruler.anchors[1].source->barycentric, (ReviewMeasurementPoint{0.5, 0.25, 0.25}));
    EXPECT_EQ(ruler.anchors[1].source->object.fingerprint, ReviewProjectSourceRevision(reopened.sources[1 - i]));
  }
  EXPECT_EQ(reopened.measurements[0].anchors[0].source->object.ifcSourceId, "#737");
  EXPECT_EQ(reopened.measurements[0].anchors[0].source->ifcSourceElement, 5u);
  EXPECT_EQ(reopened.measurements[1].anchors[0].source->object.gltfSourceNode, 12u);
  EXPECT_EQ(reopened.measurements[1].anchors[0].source->object.gltfInstance, 5u);
  const auto &loaded = reopened.measurements.back();
  EXPECT_EQ(loaded.id, 41u);
  EXPECT_FALSE(loaded.visible);
  EXPECT_EQ(loaded.kind, ReviewMeasurementKind::Chained);
  EXPECT_EQ(loaded.displayUnit, ReviewMeasurementDisplayUnit::Millimeters);
  EXPECT_EQ(loaded.canonicalValue, chain.canonicalValue);
  ASSERT_EQ(loaded.anchors.size(), 3u);
  EXPECT_FALSE(loaded.anchors.back().fromGeometry);
}

TEST_F(ReviewProjectTest, PersistsStaleFaceWitnessAndItsLastVerifiedValue) {
  auto project = Project();
  auto ruler = VerifiedRuler(project.sources[0], 17, 1.0);
  ruler.status = ReviewMeasurementStatus::SourceChanged;
  ruler.anchors.back().status = ReviewMeasurementStatus::SourceChanged;
  project.measurements.push_back(ruler);
  project.sources.erase(project.sources.begin());
  SaveReviewProject(manifest, project);
  const auto reopened = LoadReviewProject(manifest);
  ASSERT_EQ(reopened.measurements.size(), 1u);
  ASSERT_EQ(reopened.sources.size(), 1u);
  const auto &saved = reopened.measurements.front();
  EXPECT_EQ(saved.status, ReviewMeasurementStatus::SourceChanged);
  EXPECT_EQ(saved.canonicalValue, 2.0);
  ASSERT_TRUE(saved.anchors.back().source);
  EXPECT_EQ(saved.anchors.back().status, ReviewMeasurementStatus::SourceChanged);
  EXPECT_EQ(saved.anchors.back().source->object.sourceKey, "primary");
  EXPECT_EQ(saved.anchors.back().source->object.fingerprint, ruler.anchors.back().source->object.fingerprint);
  EXPECT_EQ(saved.anchors.back().source->localFace, ruler.anchors.back().source->localFace);
}

TEST_F(ReviewProjectTest, RetainsEdgeAngleWitnessAndExportsExactValuesWithProvenance) {
  auto project = Project();
  auto ruler = VerifiedRuler(project.sources[1], 7, 0.001);
  ruler.name = "=Clear span, \"south\"";
  ruler.displayUnit = ReviewMeasurementDisplayUnit::Millimeters;
  ruler.status = ReviewMeasurementStatus::Ambiguous;
  ruler.canonicalValue = std::nextafter(2.0, 3.0);
  auto angle = VerifiedRuler(project.sources[0], 8, 1.0);
  angle.kind = ReviewMeasurementKind::EdgeAngle;
  angle.displayUnit = ReviewMeasurementDisplayUnit::Degrees;
  angle.canonicalUnit = ReviewMeasurementCanonicalUnit::Radians;
  angle.canonicalValue = std::numbers::pi / 2.0;
  angle.horizontalDistance.reset();
  angle.elevationDelta.reset();
  for (auto &anchor : angle.anchors) {
    anchor.snapKind = ReviewMeasurementSnapKind::Edge;
    anchor.worldEdge = std::array{ReviewMeasurementPoint{0, 0, 0}, ReviewMeasurementPoint{0, 1, 0}};
    anchor.source->edgeCorners = std::array{0u, 2u};
  }
  project.measurements = {ruler, angle};
  SaveReviewProject(manifest, project);
  const auto loaded = LoadReviewProject(manifest);
  ASSERT_EQ(loaded.measurements.size(), 2u);
  ASSERT_TRUE(loaded.measurements[1].anchors.front().source);
  EXPECT_EQ(loaded.measurements[1].anchors.front().source->edgeCorners, (std::array{0u, 2u}));
  EXPECT_EQ(loaded.measurements[1].anchors.front().worldEdge, angle.anchors.front().worldEdge);

  const auto table = folder / "measurements.csv";
  SaveReviewMeasurementsCsv(table, loaded);
  const auto csv = ReadText(table);
  EXPECT_NE(csv.find("canonical_value,canonical_unit,display_value,display_unit"), std::string::npos);
  EXPECT_NE(csv.find("\"'=Clear span, \"\"south\"\"\""), std::string::npos);
  EXPECT_NE(csv.find("\"Ambiguous\",2.0000000000000004,\"m\""), std::string::npos);
  EXPECT_NE(csv.find("90,\"deg\""), std::string::npos);
  EXPECT_NE(csv.find("\"\"sourceKey\"\":\"\"bim\"\""), std::string::npos);
  EXPECT_NE(csv.find(project.sources[1].fingerprint.digest), std::string::npos);
}

TEST_F(ReviewProjectTest, RejectsInvalidMeasurementWritesAndProtectsReferencedCsv) {
  auto project = Project();
  project.measurements.push_back(VerifiedRuler(project.sources[0], 4, 1.0));
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  auto broken = project;
  broken.measurements.front().anchors.front().source->barycentric = {0.75, 0.75, -0.5};
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);
  broken = project;
  broken.measurements.push_back(broken.measurements.front());
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);
  broken = project;
  broken.measurements.front().canonicalUnit = ReviewMeasurementCanonicalUnit::Radians;
  EXPECT_THROW(SaveReviewProject(manifest, broken), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), original);

  const auto table = folder / "linked-annotation.csv";
  project.annotationPaths.push_back(table);
  writeFileAtomically(table, "existing review artifact");
  EXPECT_THROW(SaveReviewMeasurementsCsv(table, project), std::invalid_argument);
  EXPECT_EQ(ReadText(table), "existing review artifact");
}

ReviewMeasurement PlanarOutline() {
  ReviewMeasurement area{.id = 18, .name = "Courtyard with an opening", .kind = ReviewMeasurementKind::PlanarArea,
      .canonicalUnit = ReviewMeasurementCanonicalUnit::SquareMeters, .canonicalValue = 11.0,
      .calibrationStatus = ReviewMeasurementCalibrationStatus::Known, .metersPerRendererUnit = 1.0,
      .status = ReviewMeasurementStatus::Verified, .loopVertexCounts = {4, 4}, .plane = ReviewMeasurementPlane::XZ};
  constexpr std::array<ReviewMeasurementPoint, 8> vertices{{
      {0, 0, 0}, {4, 0, 0}, {4, 0, 3}, {0, 0, 3}, {1, 0, 1}, {2, 0, 1}, {2, 0, 2}, {1, 0, 2}}};
  for (const auto &vertex : vertices)
    area.anchors.push_back({.worldPosition = vertex, .status = ReviewMeasurementStatus::Verified});
  return area;
}

ReviewMeasurement MeshQuantity(const ReviewProject &project, ReviewMeasurementKind kind) {
  const bool volume = kind == ReviewMeasurementKind::SolidVolume || kind == ReviewMeasurementKind::RegionVolume;
  auto quantity = VerifiedRuler(project.sources[0], 31, 1.0);
  quantity.kind = kind;
  quantity.name = "Selected material faces";
  quantity.canonicalValue = volume ? 6.0 : 2.75;
  quantity.canonicalUnit = volume ? ReviewMeasurementCanonicalUnit::CubicMeters : ReviewMeasurementCanonicalUnit::SquareMeters;
  quantity.horizontalDistance.reset();
  quantity.elevationDelta.reset();
  quantity.anchors.back() = GeometryAnchor(project.sources[1], 1.0, 4.0);
  return quantity;
}

TEST_F(ReviewProjectTest, OpensVersionTwoMeasurementsWithNoShapeDefinition) {
  auto project = Project();
  project.measurements.push_back(VerifiedRuler(project.sources.front(), 10, 1.0));
  auto area = PlanarOutline();
  area.loopVertexCounts.clear();
  area.plane = ReviewMeasurementPlane::AsDrawn;
  area.status = ReviewMeasurementStatus::Unverified;
  project.measurements.push_back(area);
  SaveReviewProject(manifest, project);
  auto legacy = ReadText(manifest);
  for (const std::string_view field : {"      \"loopVertexCounts\": [],\n", "      \"plane\": \"asDrawn\",\n",
                                       "      \"regionBox\": null,\n"}) {
    auto position = legacy.find(field);
    ASSERT_NE(position, std::string::npos);
    while (position != std::string::npos) {
      legacy.erase(position, field.size());
      position = legacy.find(field, position);
    }
  }
  const auto status = legacy.find("\"status\": \"unverified\"");
  ASSERT_NE(status, std::string::npos);
  legacy.erase(status + std::string_view("\"status\": \"").size(), 2);
  const auto version = legacy.find("\"version\": 3");
  ASSERT_NE(version, std::string::npos);
  legacy[version + std::string_view("\"version\": ").size()] = '2';
  writeFileAtomically(manifest, legacy);

  const auto reopened = LoadReviewProject(manifest);
  ASSERT_EQ(reopened.measurements.size(), 2u);
  EXPECT_EQ(reopened.measurements[0].kind, ReviewMeasurementKind::TwoPoint);
  EXPECT_EQ(reopened.measurements[0].status, ReviewMeasurementStatus::Verified);
  EXPECT_EQ(reopened.measurements[1].kind, ReviewMeasurementKind::PlanarArea);
  EXPECT_EQ(reopened.measurements[1].status, ReviewMeasurementStatus::Unverified);
  EXPECT_EQ(reopened.measurements[1].canonicalValue, 11.0);
  EXPECT_TRUE(reopened.measurements[1].loopVertexCounts.empty());
  EXPECT_NO_THROW(SaveReviewProject(manifest, reopened));
}

TEST_F(ReviewProjectTest, RoundTripsPlanarLoopsProjectedSurfaceAndOrientedRegionProvenance) {
  auto project = Project();
  project.measurements.push_back(PlanarOutline());
  auto surface = MeshQuantity(project, ReviewMeasurementKind::SurfaceArea);
  surface.plane = ReviewMeasurementPlane::XY;
  project.measurements.push_back(surface);
  auto region = MeshQuantity(project, ReviewMeasurementKind::RegionVolume);
  region.id = 32;
  region.regionBox = ReviewMeasurementRegionBox{.center = {9.125, 2.75, -3.125},
      .rotationDegrees = {14.5, -30.25, 75.5}, .dimensions = {2, 3, 5}};
  region.status = ReviewMeasurementStatus::SourceChanged;
  region.anchors.back().status = ReviewMeasurementStatus::SourceChanged;
  project.measurements.push_back(region);
  SaveReviewProject(manifest, project);
  const auto saved = LoadReviewProject(manifest);
  ASSERT_EQ(saved.measurements.size(), 3u);
  EXPECT_EQ(saved.measurements[0].loopVertexCounts, (std::vector<uint32_t>{4, 4}));
  EXPECT_EQ(saved.measurements[0].plane, ReviewMeasurementPlane::XZ);
  EXPECT_EQ(saved.measurements[0].anchors[4].worldPosition, (ReviewMeasurementPoint{1, 0, 1}));
  EXPECT_EQ(saved.measurements[0].canonicalValue, 11.0);
  EXPECT_EQ(saved.measurements[1].plane, ReviewMeasurementPlane::XY);
  ASSERT_TRUE(saved.measurements[1].anchors[1].source);
  EXPECT_EQ(saved.measurements[1].anchors[1].source->object.sourceKey, "bim");
  EXPECT_EQ(saved.measurements[2].regionBox, region.regionBox);
  EXPECT_EQ(saved.measurements[2].canonicalValue, 6.0);
  EXPECT_EQ(saved.measurements[2].status, ReviewMeasurementStatus::SourceChanged);
  const auto csv = ExportReviewMeasurementsCsv(saved.measurements);
  EXPECT_NE(csv.find("plane,loop_vertex_counts_json,region_box_json"), std::string::npos);
  EXPECT_NE(csv.find(",\"xz\",\"[4,4]\",\r\n"), std::string::npos);
  EXPECT_NE(csv.find(",\"xy\",,\r\n"), std::string::npos);
  EXPECT_NE(csv.find("\"\"center\"\":[9.125,2.75,-3.125]"), std::string::npos);
  EXPECT_NE(csv.find("\"\"dimensions\"\":[2.0,3.0,5.0]"), std::string::npos);
  EXPECT_NE(csv.find("\"\"rotationDegrees\"\":[14.5,-30.25,75.5]"), std::string::npos);
}

ReviewMeasurement CircleAnnotation(const ReviewProjectSource &source, uint32_t id, double scale,
                                    ReviewMeasurementCircleMode mode, uint32_t instance) {
  ReviewMeasurement circle{
      .id = id, .name = "Tilted ring " + std::to_string(id), .kind = ReviewMeasurementKind::Circle,
      .displayUnit = ReviewMeasurementDisplayUnit::Millimeters, .canonicalUnit = ReviewMeasurementCanonicalUnit::Meters,
      .canonicalValue = .02, .calibrationStatus = ReviewMeasurementCalibrationStatus::Known,
      .metersPerRendererUnit = scale, .status = ReviewMeasurementStatus::Verified,
      .circle = ReviewMeasurementCircle{.mode = mode, .center = {100.0 + instance, 200.0, 300.0},
          .axis = {0.0, -.6, .8}, .radius = .01 / scale, .radialRms = .00001 / scale,
          .radialMaximum = .00002 / scale, .planarityMaximum = .000005 / scale,
          .radialTolerance = .0001 / scale, .planarityTolerance = .00005 / scale,
          .coverageDegrees = 315.0, .sampleCount = 8},
  };
  const auto &fit = *circle.circle;
  for (uint32_t index = 0; index < fit.sampleCount; ++index) {
    const double angle = 2.0 * std::numbers::pi * index / fit.sampleCount;
    const double tangent = std::sin(angle) * fit.radius;
    auto anchor = GeometryAnchor(source, scale, fit.center[0] + std::cos(angle) * fit.radius);
    anchor.worldPosition[1] = fit.center[1] + .8 * tangent;
    anchor.worldPosition[2] = fit.center[2] + .6 * tangent;
    anchor.source->triangle += index;
    if (source.kind == ReviewProjectSourceKind::PrimaryGltf) anchor.source->object.gltfInstance = instance;
    else anchor.source->ifcSourceElement = instance;
    circle.anchors.push_back(std::move(anchor));
  }
  if (mode == ReviewMeasurementCircleMode::ClosedBoundary) {
    for (size_t index = 0; index < circle.anchors.size(); ++index) {
      auto &anchor = circle.anchors[index];
      const auto &next = circle.anchors[(index + 1) % circle.anchors.size()];
      const uint32_t start = (index == 0) ? 1 : 0;
      anchor.snapKind = ReviewMeasurementSnapKind::Vertex;
      anchor.worldEdge = std::array{anchor.worldPosition, next.worldPosition};
      anchor.source->edgeCorners = std::array{start, 1u - start};
      anchor.source->barycentric = {};
      anchor.source->barycentric[start] = 1.0;
    }
  }
  return circle;
}

TEST_F(ReviewProjectTest, PersistsCalibratedCircleQualityWithDistinctInstanceWitnesses) {
  auto project = Project();
  project.measurements = {VerifiedRuler(project.sources[0], 1, 1.0),
      CircleAnnotation(project.sources[0], 2, 1.0, ReviewMeasurementCircleMode::RimPoints, 3),
      CircleAnnotation(project.sources[0], 3, 1.0, ReviewMeasurementCircleMode::ClosedBoundary, 4),
      CircleAnnotation(project.sources[1], 4, .001, ReviewMeasurementCircleMode::ClosedBoundary, 5)};
  auto &stale = project.measurements.back();
  stale.status = ReviewMeasurementStatus::SourceChanged;
  stale.anchors[0].status = ReviewMeasurementStatus::SourceChanged;
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 4"), std::string::npos);
  const auto actual = LoadReviewProject(manifest);
  ASSERT_EQ(actual.measurements.size(), project.measurements.size());
  EXPECT_FALSE(actual.measurements[0].circle);
  for (size_t index = 1; index < actual.measurements.size(); ++index) {
    const auto &expected = project.measurements[index];
    const auto &observed = actual.measurements[index];
    ASSERT_TRUE(observed.circle);
    EXPECT_EQ(observed.circle, expected.circle);
    EXPECT_DOUBLE_EQ(observed.canonicalValue, .02);
    EXPECT_EQ(observed.displayUnit, ReviewMeasurementDisplayUnit::Millimeters);
    EXPECT_EQ(observed.status, expected.status);
    ASSERT_EQ(observed.anchors.size(), expected.anchors.size());
    for (size_t sample = 0; sample < observed.anchors.size(); ++sample) {
      const auto &point = observed.anchors[sample];
      const auto &captured = expected.anchors[sample];
      ASSERT_TRUE(point.source);
      EXPECT_EQ(point.worldPosition, captured.worldPosition);
      EXPECT_EQ(point.status, captured.status);
      EXPECT_EQ(point.source->object.sourceKey, captured.source->object.sourceKey);
      EXPECT_EQ(point.source->object.fingerprint, captured.source->object.fingerprint);
      EXPECT_EQ(point.source->object.gltfInstance, captured.source->object.gltfInstance);
      EXPECT_EQ(point.source->ifcSourceElement, captured.source->ifcSourceElement);
      EXPECT_EQ(point.source->triangle, captured.source->triangle);
      EXPECT_EQ(point.source->localFace, captured.source->localFace);
      EXPECT_EQ(point.source->barycentric, captured.source->barycentric);
      EXPECT_EQ(point.source->edgeCorners, captured.source->edgeCorners);
      EXPECT_EQ(point.worldEdge, captured.worldEdge);
    }
  }
  EXPECT_EQ(FingerprintReviewProject(actual), FingerprintReviewProject(project));
  const auto csv = ExportReviewMeasurementsCsv(actual.measurements);
  EXPECT_NE(csv.find(",circle_renderer_units_json,circle_sample_count\r\n"), std::string::npos);
  EXPECT_NE(csv.find(",circle,yes,\"Verified\",0.02,\"m\",20,\"mm\","), std::string::npos);
  EXPECT_NE(csv.find("\"\"mode\"\":\"\"closedBoundary\"\""), std::string::npos);
  EXPECT_NE(csv.find("\"\"coverageDegrees\"\":315.0"), std::string::npos);
  EXPECT_NE(csv.find(",8\r\n"), std::string::npos);
}

TEST_F(ReviewProjectTest, ClosedCircleRequiresEachDirectedSourceEdgeToJoinTheNextSample) {
  auto project = Project();
  const auto circle = CircleAnnotation(project.sources[0], 4, 1.0, ReviewMeasurementCircleMode::ClosedBoundary, 2);
  project.measurements = {circle};
  auto &record = project.measurements.front();
  ASSERT_TRUE(HasClosedReviewMeasurementBoundary(record.anchors));
  ASSERT_NO_THROW(SaveReviewProject(manifest, project));
  const auto original = ReadText(manifest);

  // Exact start samples and fit quality do not reveal a gap at an edge end.
  auto &broken = record.anchors[3];
  (*broken.worldEdge)[1][1] += 1e-9;
  EXPECT_FALSE(HasClosedReviewMeasurementBoundary(record.anchors));
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), original);
  EXPECT_EQ(broken.worldPosition, circle.anchors[3].worldPosition);
  EXPECT_EQ(record.circle, circle.circle);

  record = circle;
  auto &closing = (*record.anchors.back().worldEdge)[1][0];
  closing = std::nextafter(closing, std::numeric_limits<double>::infinity());
  EXPECT_TRUE(HasClosedReviewMeasurementBoundary(record.anchors));
  closing += 1e-9;
  EXPECT_FALSE(HasClosedReviewMeasurementBoundary(record.anchors));

  record = circle;
  std::swap((*record.anchors.front().source->edgeCorners)[0], (*record.anchors.front().source->edgeCorners)[1]);
  EXPECT_FALSE(HasClosedReviewMeasurementBoundary(record.anchors));
  record = circle;
  record.anchors.front().worldEdge.reset();
  EXPECT_FALSE(HasClosedReviewMeasurementBoundary(record.anchors));
}

TEST_F(ReviewProjectTest, RejectsBadCircleMetadataBeforePublishingAndThroughOlderSchemas) {
  auto project = Project();
  const auto circle = CircleAnnotation(project.sources[0], 4, 1.0, ReviewMeasurementCircleMode::ClosedBoundary, 2);
  project.measurements = {circle};
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  auto &measurement = project.measurements.front();
  measurement.circle->axis = {0, 0, 0};
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.circle->radialMaximum = .002;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.circle->radialRms = .00003;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.circle->sampleCount = 5;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.circle->sampleCount = 10;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.canonicalValue = .01;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.anchors[0].source.reset();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = circle;
  measurement.circle.reset();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), original);

  auto old = original;
  const auto version = old.find("\"version\": 4");
  ASSERT_NE(version, std::string::npos);
  old[version + std::string_view("\"version\": ").size()] = '3';
  writeFileAtomically(manifest, old);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
}

ReviewMeasurement ThicknessAnnotation(const ReviewProjectSource &source, uint32_t id, double scale,
                                      ReviewMeasurementThicknessMode mode) {
  const bool explicitDirection = mode == ReviewMeasurementThicknessMode::ExplicitWorld;
  const auto direction = explicitDirection ? ReviewMeasurementPoint{.6, 0.0, -.8}
                                           : ReviewMeasurementPoint{0.0, 0.0, -1.0};
  const double distance = explicitDirection ? .005 : .004;
  auto entry = GeometryAnchor(source, scale, 4.0);
  auto exit = entry;
  for (size_t axis = 0; axis < direction.size(); ++axis)
    exit.worldPosition[axis] += distance / scale * direction[axis];
  exit.source->triangle += 1;
  exit.source->localFace[0][2] = -distance / scale;
  exit.source->barycentric = {.25, .25, .50};
  // Material/primitive draws can differ while sharing the source occurrence.
  if (source.kind == ReviewProjectSourceKind::PrimaryGltf) ++*exit.source->object.gltfPrimitive;
  else ++*exit.source->ifcSourceElement;
  return {.id = id, .name = explicitDirection ? "Oblique wall" : "Wall normal",
          .kind = ReviewMeasurementKind::Thickness, .displayUnit = ReviewMeasurementDisplayUnit::Millimeters,
          .canonicalUnit = ReviewMeasurementCanonicalUnit::Meters, .canonicalValue = distance,
          .calibrationStatus = ReviewMeasurementCalibrationStatus::Known, .metersPerRendererUnit = scale,
          .anchors = {std::move(entry), std::move(exit)}, .status = ReviewMeasurementStatus::Verified,
          .thickness = ReviewMeasurementThickness{.mode = mode, .direction = direction}};
}

TEST_F(ReviewProjectTest, RoundTripsDirectionalThicknessAndPreservesStaleSourceFaces) {
  auto project = Project();
  auto stale = ThicknessAnnotation(project.sources[0], 54, 1.0, ReviewMeasurementThicknessMode::ExplicitWorld);
  stale.status = ReviewMeasurementStatus::Unresolved;
  stale.anchors[1].status = ReviewMeasurementStatus::Unresolved;
  project.measurements = {
      ThicknessAnnotation(project.sources[1], 53, .001, ReviewMeasurementThicknessMode::InwardNormal),
      stale, CircleAnnotation(project.sources[0], 55, 1.0, ReviewMeasurementCircleMode::RimPoints, 2)};
  SaveReviewProject(manifest, project);
  EXPECT_NE(ReadText(manifest).find("\"version\": 5"), std::string::npos);
  const auto loaded = LoadReviewProject(manifest);
  ASSERT_EQ(loaded.measurements.size(), project.measurements.size());
  EXPECT_EQ(loaded.measurements[2].circle, project.measurements[2].circle);
  for (size_t index = 0; index < 2; ++index) {
    const auto &expected = project.measurements[index];
    const auto &actual = loaded.measurements[index];
    EXPECT_EQ(actual.thickness, expected.thickness);
    EXPECT_EQ(actual.canonicalValue, expected.canonicalValue);
    EXPECT_EQ(actual.status, expected.status);
    ASSERT_EQ(actual.anchors.size(), 2u);
    for (size_t anchor = 0; anchor < actual.anchors.size(); ++anchor) {
      const auto &stored = actual.anchors[anchor];
      const auto &captured = expected.anchors[anchor];
      ASSERT_TRUE(stored.source);
      EXPECT_EQ(stored.worldPosition, captured.worldPosition);
      EXPECT_EQ(stored.status, captured.status);
      EXPECT_EQ(stored.source->object, captured.source->object);
      EXPECT_EQ(stored.source->ifcSourceElement, captured.source->ifcSourceElement);
      EXPECT_EQ(stored.source->triangle, captured.source->triangle);
      EXPECT_EQ(stored.source->localFace, captured.source->localFace);
      EXPECT_EQ(stored.source->barycentric, captured.source->barycentric);
    }
  }
  EXPECT_EQ(FingerprintReviewProject(loaded), FingerprintReviewProject(project));
  const auto csv = ExportReviewMeasurementsCsv(loaded.measurements);
  EXPECT_NE(csv.find(",thickness_mode,thickness_direction_world_json\r\n"), std::string::npos);
  EXPECT_NE(csv.find(",\"inwardNormal\",\"[0.0,0.0,-1.0]\"\r\n"), std::string::npos);
  EXPECT_NE(csv.find(",\"explicitWorld\",\"[0.6,0.0,-0.8]\"\r\n"), std::string::npos);
  EXPECT_NE(csv.find(",5,\"mm\","), std::string::npos);
}

TEST_F(ReviewProjectTest, RejectsInvalidThicknessBeforePublishingOrThroughAnOlderManifest) {
  auto project = Project();
  const auto thickness = ThicknessAnnotation(project.sources[0], 54, 1.0, ReviewMeasurementThicknessMode::ExplicitWorld);
  project.measurements = {thickness};
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  auto &record = project.measurements.front();
  ++*record.anchors[1].source->object.gltfInstance;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  record = thickness;
  record.anchors[1].source.reset();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  record = thickness;
  record.thickness->direction = {0.0, 0.0, 0.0};
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  record = thickness;
  record.thickness->direction = {-.6, 0.0, .8};
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  record = thickness;
  record.canonicalValue = .004;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  record = thickness;
  record.thickness.reset();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), original);

  auto old = original;
  const auto version = old.find("\"version\": 5");
  ASSERT_NE(version, std::string::npos);
  old[version + std::string_view("\"version\": ").size()] = '4';
  writeFileAtomically(manifest, old);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
}

InspectionCharacteristic BoreCheck(uint32_t id) {
  return {.id = id, .name = "Bore", .unit = InspectionUnit::Millimeters, .nominal = 20.0,
          .lowerDeviation = -.05, .upperDeviation = .10};
}

std::vector<std::string> InspectionCsvCells(std::string_view row) {
  std::vector<std::string> cells(1);
  bool quoted = false;
  for (size_t index = 0; index < row.size(); ++index) {
    const auto ch = row[index];
    if (ch == '"') {
      if (quoted && index + 1 < row.size() && row[index + 1] == '"') {
        cells.back() += ch;
        ++index;
      } else {
        quoted = !quoted;
      }
    } else if (!quoted && ch == ',') {
      cells.emplace_back();
    } else {
      cells.back() += ch;
    }
  }
  return cells;
}

TEST_F(ReviewProjectTest, PersistsBaselineAcrossReattachmentAndExportsUnroundedInspection) {
  auto project = Project();
  const auto originalMeasurement = VerifiedRuler(project.sources[0], 81, 1.0);
  auto check = BoreCheck(1);
  check.name = "=Bore, \"north\"";
  check.includeLower = false;
  check.baseline = InspectionProvenanceForMeasurement(originalMeasurement);
  check.measurementId = 82;

  // Explicitly attach an observation on a new source revision. Its millimetre
  // display rounds to 20.10, but the exact metre value exceeds the upper bound.
  writeFileAtomically(primary, "revised primary glTF");
  project.sources[0].fingerprint = FingerprintFileContent(primary);
  auto revised = VerifiedRuler(project.sources[0], *check.measurementId, 1.0);
  revised.canonicalValue = .020104;
  revised.horizontalDistance = revised.canonicalValue;
  revised.anchors[1].worldPosition[0] = revised.anchors[0].worldPosition[0] + revised.canonicalValue;
  project.measurements = {revised, CircleAnnotation(project.sources[1], 91, .001, ReviewMeasurementCircleMode::RimPoints, 7)};
  auto missing = BoreCheck(2);
  missing.measurementId = 99;
  missing.baseline = check.baseline;
  auto stale = revised;
  stale.id = 83;
  stale.status = ReviewMeasurementStatus::SourceChanged;
  stale.anchors.front().status = ReviewMeasurementStatus::SourceChanged;
  project.measurements.push_back(stale);
  auto staleCheck = BoreCheck(3);
  staleCheck.measurementId = stale.id;
  staleCheck.baseline = check.baseline;
  project.inspectionChecks = {check, missing, staleCheck};

  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  EXPECT_NE(bytes.find("\"version\": 6"), std::string::npos);
  const auto loaded = LoadReviewProject(manifest);
  EXPECT_EQ(loaded.inspectionChecks, project.inspectionChecks);
  EXPECT_EQ(FingerprintReviewProject(loaded), FingerprintReviewProject(project));
  ASSERT_EQ(loaded.measurements.size(), 3u);
  EXPECT_EQ(loaded.measurements[1].circle, project.measurements[1].circle);

  const auto csv = ExportReviewInspectionCsv(loaded);
  const auto headerEnd = csv.find("\r\n");
  ASSERT_NE(headerEnd, std::string::npos);
  const auto rowEnd = csv.find("\r\n", headerEnd + 2);
  ASSERT_NE(rowEnd, std::string::npos);
  const auto columns = InspectionCsvCells(std::string_view(csv).substr(0, headerEnd));
  const auto row = InspectionCsvCells(std::string_view(csv).substr(headerEnd + 2, rowEnd - headerEnd - 2));
  ASSERT_EQ(row.size(), columns.size());
  const auto cell = [&](std::string_view column) -> const std::string & {
    const auto found = std::ranges::find(columns, column);
    if (found == columns.end()) throw std::runtime_error("inspection CSV column missing");
    return row.at(static_cast<size_t>(found - columns.begin()));
  };
  EXPECT_EQ(cell("name"), "'=Bore, \"north\"");
  EXPECT_EQ(cell("include_lower"), "false");
  EXPECT_EQ(cell("include_upper"), "true");
  EXPECT_EQ(cell("canonical_unit"), "m");
  EXPECT_DOUBLE_EQ(std::stod(cell("canonical_measured")), revised.canonicalValue);
  EXPECT_DOUBLE_EQ(std::stod(cell("canonical_upper_limit")), .0201);
  EXPECT_EQ(cell("outcome"), "aboveUpperLimit");
  EXPECT_EQ(cell("observation_origin"), "modelGeometry");
  EXPECT_EQ(cell("different_source_revision"), "true");
  ASSERT_TRUE(check.baseline && !check.baseline->sources.empty());
  EXPECT_NE(cell("baseline_provenance_json").find(check.baseline->sources.front().fingerprint.digest), std::string::npos);
  const auto current = InspectionProvenanceForMeasurement(revised);
  ASSERT_FALSE(current.sources.empty());
  EXPECT_NE(cell("current_provenance_json").find(current.sources.front().fingerprint.digest), std::string::npos);
  EXPECT_NE(csv.substr(rowEnd + 2).find("indeterminate,missingObservation,modelGeometry,99"), std::string::npos);
  const auto staleStart = csv.rfind("\r\n", csv.size() - 3);
  ASSERT_NE(staleStart, std::string::npos);
  const auto staleRow = InspectionCsvCells(std::string_view(csv).substr(staleStart + 2, csv.size() - staleStart - 4));
  ASSERT_EQ(staleRow.size(), columns.size());
  EXPECT_EQ(staleRow.at(static_cast<size_t>(std::ranges::find(columns, "outcome") - columns.begin())), "indeterminate");
  EXPECT_EQ(staleRow.at(static_cast<size_t>(std::ranges::find(columns, "indeterminate_reason") - columns.begin())), "sourceChanged");
  EXPECT_TRUE(staleRow.at(static_cast<size_t>(std::ranges::find(columns, "canonical_measured") - columns.begin())).empty());

  auto old = bytes;
  const auto version = old.find("\"version\": 6");
  ASSERT_NE(version, std::string::npos);
  old[version + std::string_view("\"version\": ").size()] = '5';
  writeFileAtomically(manifest, old);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
}

TEST_F(ReviewProjectTest, RetainsPortableRegisteredSurveyAndProtectsInspectionExportTargets) {
  auto project = Project();
  auto check = BoreCheck(12);
  check.survey = InspectionSurveyObservation{
      .value = .0201, .unit = InspectionUnit::Meters, .verified = true,
      .provenance = {.origin = InspectionObservationOrigin::RegisteredSurvey,
          .sources = {{std::string(kInspectionSurveyDatasetSourceKey), FingerprintFileContent(dependency)},
                      {std::string(kInspectionSurveyObservationSourceKey), FingerprintFileContent(annotation)}},
          .reference = "Station B, observation 13", .registration = "RTN registry sample 2"}};
  check.baseline = check.survey->provenance;
  project.inspectionChecks = {check};
  SaveReviewProject(manifest, project);
  const auto bytes = ReadText(manifest);
  const auto reopened = LoadReviewProject(manifest);
  EXPECT_EQ(reopened.inspectionChecks, project.inspectionChecks);
  const auto csv = ExportReviewInspectionCsv(reopened);
  EXPECT_NE(csv.find("pass,none,registeredSurvey"), std::string::npos);
  EXPECT_NE(csv.find(check.survey->provenance.reference), std::string::npos);
  EXPECT_NE(csv.find(check.survey->provenance.registration), std::string::npos);
  for (const auto &source : check.survey->provenance.sources)
    EXPECT_NE(csv.find(source.fingerprint.digest), std::string::npos);

  auto unsaved = reopened;
  // A standalone table can receive incomplete source rows used only to
  // protect loaded asset paths and dependencies from being overwritten.
  unsaved.sources[0].key.clear();
  const auto report = folder / "inspection.csv";
  SaveReviewInspectionCsv(report, unsaved, manifest, false);
  EXPECT_EQ(ReadText(report), csv);
  EXPECT_THROW(SaveReviewInspectionCsv(report, reopened, manifest, false), std::runtime_error);
  EXPECT_EQ(ReadText(report), csv);

  const auto alias = folder / "project-alias.csv";
  fs::create_hard_link(manifest, alias);
  EXPECT_THROW(SaveReviewInspectionCsv(alias, reopened, manifest), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), bytes);
  const auto sourceAlias = folder / "model-alias.csv";
  const auto originalSource = FingerprintFileContent(primary);
  fs::create_hard_link(primary, sourceAlias);
  EXPECT_THROW(SaveReviewInspectionCsv(sourceAlias, reopened, manifest), std::invalid_argument);
  EXPECT_EQ(FingerprintFileContent(primary), originalSource);
  auto invalid = reopened;
  invalid.inspectionChecks[0].measurementId = 81;
  EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
  invalid = reopened;
  invalid.inspectionChecks[0].survey->provenance.sources.pop_back();
  EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
  invalid = reopened;
  invalid.inspectionChecks[0].id = std::numeric_limits<uint32_t>::max();
  EXPECT_THROW(SaveReviewProject(manifest, invalid), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), bytes);
}

TEST_F(ReviewProjectTest, RejectsInvalidLoopPartitionsAndFaceCountsBeforePublishing) {
  auto project = Project();
  project.measurements = {PlanarOutline()};
  SaveReviewProject(manifest, project);
  const auto original = ReadText(manifest);
  for (const auto &badPartition : {std::vector<uint32_t>{}, {2, 6}, {4, 3}, {4, 5},
                                  {4, std::numeric_limits<uint32_t>::max()}}) {
    project.measurements.front().loopVertexCounts = badPartition;
    EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  }
  auto &measurement = project.measurements.front();
  measurement.anchors.resize(kMaxReviewMeasurementPlanarVertices + 1);
  measurement.loopVertexCounts = {static_cast<uint32_t>(measurement.anchors.size())};
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = MeshQuantity(project, ReviewMeasurementKind::SolidVolume);
  measurement.anchors.resize(kMaxReviewMeasurementMeshFaces + 1);
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement = MeshQuantity(project, ReviewMeasurementKind::SurfaceArea);
  measurement.anchors.back().source.reset();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest), original);
}

TEST_F(ReviewProjectTest, RejectsMissingDegenerateAndInapplicableBoxes) {
  auto project = Project();
  project.measurements = {MeshQuantity(project, ReviewMeasurementKind::RegionArea)};
  auto &measurement = project.measurements.front();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement.regionBox = ReviewMeasurementRegionBox{};
  EXPECT_NO_THROW(SaveReviewProject(manifest, project));
  measurement.regionBox->dimensions[0] = 0;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement.regionBox = ReviewMeasurementRegionBox{};
  measurement.regionBox->rotationDegrees[1] = std::numeric_limits<double>::infinity();
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement.regionBox = ReviewMeasurementRegionBox{};
  measurement.plane = ReviewMeasurementPlane::XY;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
  measurement.kind = ReviewMeasurementKind::SurfaceArea;
  EXPECT_THROW(SaveReviewProject(manifest, project), std::invalid_argument);
}

}  // namespace
}  // namespace container::util
