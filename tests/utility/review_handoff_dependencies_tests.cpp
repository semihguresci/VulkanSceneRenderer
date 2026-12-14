#include "ReviewHandoffDependencies.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>

namespace container::util::detail {
namespace {

namespace fs = std::filesystem;

class HandoffDependencies : public testing::Test {
protected:
  fs::path root;

  void SetUp() override {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    root = fs::temp_directory_path() / ("review-companions-" + std::to_string(stamp));
    ASSERT_TRUE(fs::create_directory(root));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(root, ec);
  }

  fs::path write(const fs::path& path, std::string_view content) {
    fs::create_directories((root / path).parent_path());
    std::ofstream file(root / path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << content;
    file.close();
    return root / path;
  }

  ReviewProjectDependency dependency(const fs::path& path, std::string_view content) {
    return {path, FingerprintFileContent(write(path, content))};
  }
};

TEST_F(HandoffDependencies, GltfInventoryIncludesDecodedBuffersImagesAndIesButSkipsEmbeddedData) {
  const auto model = write("room.gltf", R"({
    "asset":{"version":"2.0"}, "buffers":[{"uri":"data:application/octet-stream;base64,QQ=="},{"uri":"buf%20data.bin"}],
    "images":[{"uri":"room+paint.png"},{"uri":"data:image/png;base64,QQ=="},{"bufferView":0}],
    "extensions":{"EXT_lights_ies":{"lights":[{"uri":"lamp+table.ies"}]}}
  })");
  std::vector deps{dependency("room paint.png", "texture"), dependency("buf data.bin", "vertices"),
                   dependency("lamp+table.ies", "profile")};
  const auto scan = DiscoverHandoffCompanions(model, "gltf", deps);
  EXPECT_TRUE(scan.files.empty());
  EXPECT_TRUE(scan.diagnostics.empty());
  deps.pop_back();
  auto rejected = DiscoverHandoffCompanions(model, "gltf", deps);
  ASSERT_EQ(rejected.diagnostics.size(), 1u);
  EXPECT_NE(rejected.diagnostics.front().find("lamp+table.ies"), std::string::npos);
  deps.push_back(dependency("unused.bin", "other revision"));
  EXPECT_EQ(DiscoverHandoffCompanions(model, "gltf", deps).diagnostics.size(), 2u);
}

TEST_F(HandoffDependencies, GlbReadsOnlyJsonChunkAndChecksItsExternalImages) {
  std::string json = R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4}],"images":[{"uri":"brick.png"}]})";
  while (json.size() % 4) json += ' ';
  std::string glb;
  auto word = [&](uint32_t value) {
    for (unsigned i = 0; i < 32; i += 8) glb += static_cast<char>((value >> i) & 255);
  };
  word(0x46546c67);
  word(2);
  word(static_cast<uint32_t>(32 + json.size()));
  word(static_cast<uint32_t>(json.size()));
  word(0x4e4f534a);
  glb += json;
  word(4);
  word(0x004e4942);
  word(0x12345678);
  const auto path = write("room.glb", glb);
  const std::vector deps{dependency("brick.png", "pixels")};
  EXPECT_TRUE(DiscoverHandoffCompanions(path, "gltf", deps).diagnostics.empty());
  EXPECT_FALSE(DiscoverHandoffCompanions(path, "gltf", {}).diagnostics.empty());
  write("room.glb", glb.substr(0, glb.size() - 2));
  EXPECT_FALSE(DiscoverHandoffCompanions(path, "gltf", deps).diagnostics.empty());
}

TEST_F(HandoffDependencies, LinkedGltfAliasesResolveAgainstParentFileTable) {
  const auto model = write("assembly.gltf", R"({
    "asset":{"version":"2.1"},"nodes":[{"externalAsset":0},{"externalAsset":0}],
    "externalAssets":[{"file":0}],
    "files":[{"uri":"models/part.gltf","mimeType":"model/gltf+json","aliases":[{"alias":"a.png","file":1}]},
             {"uri":"images/a.png","mimeType":"image/png"}]
  })");
  std::vector deps{dependency("models/part.gltf", R"({"images":[{"uri":"a.png"}],"buffers":[{"uri":"v.bin"}]})"),
                   dependency("images/a.png", "paint"), dependency("models/v.bin", "positions")};
  EXPECT_TRUE(DiscoverHandoffCompanions(model, "gltf", deps).diagnostics.empty());
  deps.pop_back();
  auto result = DiscoverHandoffCompanions(model, "gltf", deps);
  ASSERT_EQ(result.diagnostics.size(), 1u);
  EXPECT_NE(result.diagnostics.front().find("v.bin"), std::string::npos);
}

TEST_F(HandoffDependencies, NonportableAndAmbiguousResourcesAreBlocked) {
  for (const auto* uri : {"file:///absolute.bin", "C%3a/secret", "http://example.invalid/part.glb",
                          "%2Foutside.bin", "\\\\share", "bad%2", "%00", "./"}) {
    SCOPED_TRACE(uri);
    const auto model = write("test.gltf", std::string(R"({"buffers":[{"uri":")") + uri + R"("}]})");
    EXPECT_FALSE(DiscoverHandoffCompanions(model, "gltf", {}).diagnostics.empty());
  }
  const auto duplicate = write("test.gltf", R"({"buffers":[],"buffers":[{"uri":"a.bin"}]})");
  EXPECT_FALSE(DiscoverHandoffCompanions(duplicate, "gltf", {}).diagnostics.empty());
  std::stop_source cancel;
  cancel.request_stop();
  EXPECT_THROW((void)DiscoverHandoffCompanions(duplicate, "gltf", {}, cancel.get_token()), ModelImportCancelled);
}

TEST_F(HandoffDependencies, IfcxTracksImportedLayersAndDiscoversMaterialImagesRelativeToEachLayer) {
  const auto rootLayer = write("assembly.ifcx", R"({"imports":[{"uri":"layers/frame.ifcx#default"}],
    "data":[{"attributes":{"gltf::material":{"emissiveTexture":"emissive.png"}}}]})");
  const std::vector deps{dependency("layers/frame.ifcx", R"({"data":[{"attributes":{"gltf::material":{
    "pbrMetallicRoughness":{"baseColorTexture":"steel.png","metallicRoughnessTexture":"steel.png"},
    "normalTexture":{"texture":"normal.png"},"occlusionTexture":{"texture":"../shade.png"}
  }}}]})")};
  const auto scan = DiscoverHandoffCompanions(rootLayer, "bim", deps);
  EXPECT_TRUE(scan.diagnostics.empty());
  EXPECT_EQ(scan.files, (std::vector<fs::path>{"emissive.png", "layers/normal.png", "layers/steel.png", "shade.png"}));
  EXPECT_FALSE(DiscoverHandoffCompanions(rootLayer, "bim", {}).diagnostics.empty());
  const auto absolute = write("unsafe.ifcx", R"({"imports":[{"uri":"file:///external.ifcx"}]})");
  EXPECT_FALSE(DiscoverHandoffCompanions(absolute, "bim", {}).diagnostics.empty());
  EXPECT_TRUE(DiscoverHandoffCompanions(write("site.ifc", "STEP"), "bim", {}).diagnostics.empty());
  EXPECT_TRUE(DiscoverHandoffCompanions(write("site.bim", "{}"), "bim", {}).diagnostics.empty());
}

TEST_F(HandoffDependencies, BcfCollectsLooseTopicsViewpointsSnapshotsAndNativeSidecars) {
  const auto markup = write("markup.bcf", R"(<?xml version="1.0"?>
    <Markup><Topic Guid="a">
      <!-- <Viewpoints Snapshot="ignored.png" /> -->
      <Viewpoints><ViewPoint Guid="b">
        <Viewpoint>views/one.bcfv</Viewpoint><Snapshot>views/A&amp;B.png</Snapshot>
      </ViewPoint></Viewpoints></Topic>
      <Viewpoints Guid='c'><Viewpoint>two.bcfv</Viewpoint><Snapshot>second.png</Snapshot></Viewpoints>
      <Viewpoints><ViewPoint Guid="d" Viewpoint="three.bcfv" Snapshot="third.png" /></Viewpoints>
      <Comment><Viewpoint Guid="b"/></Comment>
    </Markup>)");
  write("markup.bcf.container.xml", "native topic");
  write("views/one.bcfv.container.xml", "native viewpoint");
  write("unrelated.png", "exclude");
  auto scan = DiscoverHandoffCompanions(markup, "annotation", {});
  EXPECT_TRUE(scan.diagnostics.empty());
  EXPECT_EQ(scan.files, (std::vector<fs::path>{"markup.bcf.container.xml", "second.png", "third.png",
      "three.bcfv", "two.bcfv", "views/A&B.png", "views/one.bcfv", "views/one.bcfv.container.xml"}));
  const auto simple = write("simple.bcf",
      "<Markup><Viewpoint>view.bcfv</Viewpoint><Snapshot>image.png</Snapshot></Markup>");
  scan = DiscoverHandoffCompanions(simple, "annotation", {});
  EXPECT_EQ(scan.files, (std::vector<fs::path>{"image.png", "view.bcfv"}));
  const auto archive = write("issue.bcfzip", "opaque package");
  scan = DiscoverHandoffCompanions(archive, "annotation", {});
  EXPECT_TRUE(scan.files.empty());
  EXPECT_TRUE(scan.diagnostics.empty());
}

TEST_F(HandoffDependencies, BcfNeverProbesOutsideTheTopicOrResolvesExternalEntities) {
  write("outside.bcfv.container.xml", "not a topic file");
  const auto markup = write("topic/markup.bcf",
      R"(<Markup><Topic/><Viewpoints Guid="v"><Viewpoint>../outside.bcfv</Viewpoint></Viewpoints></Markup>)");
  const auto scan = DiscoverHandoffCompanions(markup, "annotation", {});
  EXPECT_EQ(scan.files, (std::vector<fs::path>{"../outside.bcfv"}));
  for (const auto* text : {
        R"(<!DOCTYPE Markup SYSTEM "external"><Markup/>)",
        R"(<Markup><Viewpoints Snapshot="https://example.invalid/s.png"/></Markup>)",
        R"(<Markup><Viewpoints><ViewPoint Viewpoint="a.bcfv"></Viewpoints></Markup>)"}) {
    write("topic/markup.bcf", text);
    EXPECT_FALSE(DiscoverHandoffCompanions(markup, "annotation", {}).diagnostics.empty());
  }
}

TEST_F(HandoffDependencies, SessionRequiresExactRecordedInventoryAndRetainsEmptyTracksAndTelemetry) {
  const auto manifest = write("session.json", R"({
    "schema":"container.camera-session","version":1,"state":"complete",
    "tracks":[{"directory":"track-000"},{"directory":"track-001"}],
    "telemetry":[{"kind":"telemetry","path":"logs/events.json"}]
  })");
  fs::create_directory(root / "track-001");
  const std::string first = R"({"schema":"container.camera-segment","version":1,
    "ordinal":1,"codec":"h264","media":"segment-000001.mp4","mediaBytes":5})";
  std::vector deps{dependency("track-000/segment-000001.json", first),
                   dependency("track-000/segment-000001.mp4", "bytes")};
  write("track-000/segment-000002.partial.mkv", "ignore");
  write("track-000/track.status.json", "ignore");
  const auto scan = DiscoverHandoffCompanions(manifest, "session", deps);
  EXPECT_TRUE(scan.diagnostics.empty());
  EXPECT_EQ(scan.directories, (std::vector<fs::path>{"track-000", "track-001"}));
  EXPECT_EQ(scan.files, (std::vector<fs::path>{"logs/events.json"}));
  ++deps.back().fingerprint.byteSize;
  EXPECT_FALSE(DiscoverHandoffCompanions(manifest, "session", deps).diagnostics.empty());
  --deps.back().fingerprint.byteSize;
  write("track-000/segment-000002.json", "unrecorded");
  const auto added = DiscoverHandoffCompanions(manifest, "session", deps);
  ASSERT_EQ(added.diagnostics.size(), 1u);
  EXPECT_NE(added.diagnostics.front().find("segment-000002.json"), std::string::npos);
}

TEST_F(HandoffDependencies, RejectsOpenSessionsAndNonportableTelemetry) {
  fs::create_directory(root / "track-000");
  const auto live = write("session.json",
      R"({"schema":"container.camera-session","version":1,"state":"recording","tracks":[{"directory":"track-000"}]})");
  EXPECT_FALSE(DiscoverHandoffCompanions(live, "session", {}).diagnostics.empty());
  const auto external = write("session.json", R"({"schema":"container.camera-session","version":1,"state":"complete",
    "tracks":[{"directory":"track-000"}],"telemetry":[{"kind":"telemetry","path":"file:///data/events.csv"}]})");
  EXPECT_FALSE(DiscoverHandoffCompanions(external, "session", {}).diagnostics.empty());
}

} // namespace
} // namespace container::util::detail
