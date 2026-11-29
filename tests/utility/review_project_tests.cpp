#include "Container/utility/ReviewProject.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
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

  fs::path fixture, folder, manifest, primary, bim, dependency, texture, annotation;
};

TEST_F(ReviewProjectTest, MovesMultipleSourcesAndNativeViewTogether) {
  const auto original = Project();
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
  EXPECT_EQ(loaded.viewpointXml, "");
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

TEST_F(ReviewProjectTest, RejectsDuplicateFieldsAndUnsupportedVersion) {
  SaveReviewProject(manifest, Project());
  const auto bytes = ReadText(manifest);
  writeFileAtomically(manifest, "{\"version\":1," + bytes.substr(1));
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
  auto future = bytes;
  const auto version = future.find("\"version\": 1");
  ASSERT_NE(version, std::string::npos);
  future[version + std::string_view("\"version\": ").size()] = '2';
  writeFileAtomically(manifest, future);
  EXPECT_THROW((void)LoadReviewProject(manifest), std::invalid_argument);
}

}  // namespace
}  // namespace container::util
