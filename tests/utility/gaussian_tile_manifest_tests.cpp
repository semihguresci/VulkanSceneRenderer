#include "Container/utility/GaussianTileManifest.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <stdexcept>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

class GaussianTileManifestTests : public testing::Test {
 protected:
  void SetUp() override {
    fixture_ = fs::temp_directory_path() / ("container-gaussian-tiles-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ownsFixture_ = fs::create_directory(fixture_);
    ASSERT_TRUE(ownsFixture_);
    EXPECT_TRUE(fs::create_directory(fixture_ / "tiles"));
    manifestPath_ = fixture_ / "district.vsrtiles";
    rootPath_ = fixture_ / "tiles" / "root.SPZ";
    writeFileAtomically(rootPath_, "original tile");
    const auto receipt = FingerprintFileContent(rootPath_);
    const Json root{{"id", "root"}, {"origin", {64131.000125, 300.0, -63317.0}},
        {"boundsMin", {-60.0, -10.0, -60.0}}, {"boundsMax", {60.0, 30.0, 60.0}},
        {"geometricError", 0.5}, {"children", {1}}, {"gpuBytes", 19200},
        {"source", {{"path", "tiles/root.SPZ"}, {"fingerprint", {
            {"byteSize", receipt.byteSize}, {"sha256", receipt.digest}}}}}};
    auto child = root;
    child["id"] = "leaf";
    child["origin"] = {64130.0, 302.0, -63310.0};
    child["boundsMin"] = {-40.0, -7.0, -44.0};
    child["boundsMax"] = {41.0, 20.0, 39.0};
    child["source"]["path"] = "tiles/leaf.gltf";
    child["children"] = Json::array();
    child["geometricError"] = 0;
    manifest_ = {{"format", "VulkanSceneRendererGaussianTiles"}, {"version", 1}, {"root", 0},
        {"provenance", {{"captureId", "belval"}, {"method", "survey"}, {"capturedAt", ""},
            {"producer", "fixture"}, {"notes", ""}}}, {"tiles", {root, child}}};
    Write(manifest_);
  }

  void TearDown() override {
    if (ownsFixture_) {
      std::error_code error;
      fs::remove_all(fixture_, error);
    }
  }

  void Write(const Json& manifest) const {
    writeFileAtomically(manifestPath_, manifest.dump());
  }

  fs::path fixture_, manifestPath_, rootPath_;
  Json manifest_;
  bool ownsFixture_{};
};

TEST_F(GaussianTileManifestTests, LoadsMetadataAndOnlyResolvesRequestedPayloads) {
  ASSERT_FALSE(fs::exists(fixture_ / "tiles" / "leaf.gltf"));
  const auto decoded = LoadGaussianTileManifest(manifestPath_);
  EXPECT_EQ(decoded.sourceFingerprint, FingerprintFileContent(manifestPath_));
  EXPECT_EQ(decoded.provenance.captureId, "belval");
  ASSERT_EQ(decoded.tiles.size(), 2u);
  EXPECT_EQ(decoded.root, 0u);
  EXPECT_EQ(decoded.tiles[0].children, (std::vector<uint32_t>{1}));
  EXPECT_DOUBLE_EQ(decoded.tiles[0].origin[0], 64131.000125);
  EXPECT_EQ(ResolveGaussianTileSource(decoded, decoded.tiles[0]), fs::canonical(rootPath_));
  EXPECT_THROW((void)ResolveGaussianTileSource(decoded, decoded.tiles[1]), std::invalid_argument);
}

TEST_F(GaussianTileManifestTests, RejectsChangedTileBytesAtRequestTime) {
  const auto original = LoadGaussianTileManifest(manifestPath_);
  writeFileAtomically(rootPath_, "changed! tile");
  EXPECT_EQ(fs::file_size(rootPath_), original.tiles[0].fingerprint.byteSize);
  EXPECT_THROW((void)ResolveGaussianTileSource(original, original.tiles[0]), std::invalid_argument);
  writeFileAtomically(rootPath_, "changed tile size");
  EXPECT_THROW((void)ResolveGaussianTileSource(original, original.tiles[0]), std::invalid_argument);
  EXPECT_EQ(LoadGaussianTileManifest(manifestPath_).sourceFingerprint, original.sourceFingerprint);
}

TEST_F(GaussianTileManifestTests, RejectsUnsupportedSchemaPayloadAndByteReservations) {
  auto invalid = manifest_;
  invalid["version"] = 2;
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  invalid = manifest_;
  invalid["tiles"][1]["source"]["path"] = "tiles/leaf.b3dm";
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  invalid = manifest_;
  invalid["tiles"][1]["source"]["fingerprint"]["byteSize"] = kMaxGaussianTileInputBytes + 1;
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  invalid = manifest_;
  invalid["tiles"][1]["gpuBytes"] = kMaxGaussianTileGpuBytes + 1;
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);
}

TEST_F(GaussianTileManifestTests, RequiresAParentVolumeToEncloseEveryChildAfterApplyingOrigins) {
  auto invalid = manifest_;
  // Both local AABBs are valid by themselves. This origin moves the child beyond the parent's east edge.
  invalid["tiles"][1]["origin"][0] = 64170.0;
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  invalid = manifest_;
  invalid["tiles"][1]["geometricError"] = 0.5;
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  invalid = manifest_;
  invalid["tiles"][0]["children"] = {1, 1};
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);
}

TEST_F(GaussianTileManifestTests, RejectsEscapingAndDuplicatePathsAndHonorsCancellation) {
  auto invalid = manifest_;
  invalid["tiles"][1]["source"]["path"] = "tiles/../../leaf.spz";
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  invalid = manifest_;
  invalid["tiles"][1]["source"]["path"] = "TILES/ROOT.spz";
  Write(invalid);
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_), std::invalid_argument);

  Write(manifest_);
  std::stop_source cancellation;
  cancellation.request_stop();
  EXPECT_THROW((void)LoadGaussianTileManifest(manifestPath_, cancellation.get_token()), ModelImportCancelled);
}

} // namespace
} // namespace container::util
