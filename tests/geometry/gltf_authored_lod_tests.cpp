#include "Container/geometry/GltfAuthoredLod.h"
#include "Container/geometry/GltfModelLoader.h"
#include "Container/geometry/GltfSceneCatalog.h"
#include "Container/utility/GltfSceneInstancing.h"
#include "Container/utility/GltfSceneSelection.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace gltf = container::geometry::gltf;
namespace scene = container::scene;
using Json = nlohmann::json;
using Value = tinygltf::Value;
constexpr auto lod = gltf::kAuthoredGltfLodExtension;
constexpr auto hint = "MSFT_screencoverage";

class FixtureFiles {
public:
  FixtureFiles() {
    static std::atomic_uint64_t sequence{};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto base = fs::temp_directory_path();
    do {
      directory_ = base / ("container-authored-lod-" + std::to_string(stamp) + "-" +
                           std::to_string(sequence++));
    } while (!fs::create_directory(directory_));
  }

  ~FixtureFiles() {
    std::error_code ignored;
    for (const auto* name : {"lod.gltf", "lod.glb", "triangle.bin"})
      fs::remove(directory_ / name, ignored);
    fs::remove(directory_, ignored);
  }

  std::string write(Json document, bool binary = false) const {
    const auto path = directory_ / (binary ? "lod.glb" : "lod.gltf");
    std::ofstream output(path, std::ios::binary);
    if (!binary) {
      document["buffers"][0]["uri"] = "triangle.bin";
      output << document.dump();
      std::ofstream vertices(directory_ / "triangle.bin", std::ios::binary);
      writeVertices(vertices);
      vertices.close();
      if (!vertices) throw std::runtime_error("Could not write LOD geometry fixture");
    } else {
      auto text = document.dump();
      text.append((4 - text.size() % 4) % 4, ' ');
      constexpr uint32_t vertexBytes = 36;
      word(output, 0x46546c67); // glTF
      word(output, 2);
      word(output, static_cast<uint32_t>(28 + text.size() + vertexBytes));
      word(output, static_cast<uint32_t>(text.size()));
      word(output, 0x4e4f534a); // JSON
      output << text;
      word(output, vertexBytes);
      word(output, 0x004e4942); // BIN
      writeVertices(output);
    }
    output.close();
    if (!output) throw std::runtime_error("Could not write LOD source fixture");
    return path.string();
  }

private:
  static void word(std::ofstream& output, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
      output.put(static_cast<char>((value >> shift) & 0xff));
  }

  static void writeVertices(std::ofstream& output) {
    for (const float value : std::array{0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f})
      word(output, std::bit_cast<uint32_t>(value));
  }

  fs::path directory_;
};

Json fixture() {
  return Json::parse(R"({
    "asset":{"version":"2.0"},
    "extensionsUsed":["MSFT_lod"],
    "buffers":[{"byteLength":36}],
    "bufferViews":[{"buffer":0,"byteLength":36}],
    "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],
    "meshes":[
      {"primitives":[{"attributes":{"POSITION":0},"material":0}]},
      {"primitives":[{"attributes":{"POSITION":0},"material":1}]},
      {"primitives":[{"attributes":{"POSITION":0},"material":2}]}
    ],
    "nodes":[
      {"name":"High","mesh":0,"extensions":{"MSFT_lod":{"ids":[2.0,1e0],"extras":{"retained":true}}},
       "extras":{"MSFT_screencoverage":[0.50,0.20,0.01],"app-note":"keep"}},
      {"name":"Low","mesh":1},
      {"name":"Medium","mesh":2,"children":[3]},
      {"name":"Medium attachment","mesh":1},
      {"name":"Independent","mesh":0}
    ],
    "materials":[
      {"name":"High material","extensions":{"MSFT_lod":{"ids":[2,1]}}},
      {"name":"Low material"},
      {"name":"Medium material"}
    ]
  })");
}

void expectRejected(const FixtureFiles& files, Json document, std::string_view reason, bool binary = false) {
  auto validationInput = document;
  EXPECT_THROW((void)gltf::NormalizeGltfAuthoredLodJson(validationInput), std::invalid_argument);
  try {
    (void)gltf::LoadModelWithSource(files.write(std::move(document), binary));
    ADD_FAILURE() << "Expected MSFT_lod loader error for " << reason;
  } catch (const std::runtime_error& error) {
    const std::string_view message(error.what());
    EXPECT_NE(message.find("MSFT_lod"), std::string_view::npos) << message;
    EXPECT_NE(message.find(reason), std::string_view::npos) << message;
  }
}

TEST(GltfAuthoredLod, LoadsOrderedNodesAndMaterialsInBothContainers) {
  const FixtureFiles files;
  for (const bool binary : {false, true}) {
    SCOPED_TRACE(binary ? "GLB" : "glTF");
    const auto loaded = gltf::LoadModelWithSource(files.write(fixture(), binary));
    const auto& source = loaded.gltfModel;
    EXPECT_EQ(loaded.model.primitiveRanges().size(), 3u);
    ASSERT_EQ(source.nodes.size(), 5u);
    EXPECT_EQ(source.nodes[0].lods, (std::vector<int>{2, 1}));
    const auto& payload = source.nodes[0].extensions.at(lod);
    EXPECT_EQ(payload.Get("ids").Get(0).Get<int>(), 2);
    EXPECT_EQ(payload.Get("ids").Get(1).Get<int>(), 1);
    EXPECT_TRUE(payload.Get("extras").Get("retained").Get<bool>());
    EXPECT_EQ(source.nodes[0].extras.Get("app-note").Get<std::string>(), "keep");
    const auto catalog = gltf::BuildAuthoredGltfLodCatalog(source);
    const auto* node = catalog.nodeChain(0);
    const auto* material = catalog.materialChain(0);
    ASSERT_TRUE(node && material);
    EXPECT_EQ(node->levels, (std::vector<uint32_t>{0, 2, 1}));
    EXPECT_EQ(material->levels, (std::vector<uint32_t>{0, 2, 1}));
    EXPECT_TRUE(node->authoredCoverage);
    EXPECT_EQ(node->minimumCoverage, (std::vector<float>{.5f, .2f, .01f}));
    EXPECT_FALSE(material->authoredCoverage);
    EXPECT_EQ(material->minimumCoverage, (std::vector<float>{.25f, .0625f, 0.f}));
  }
}

TEST(GltfAuthoredLod, RejectsMalformedRawReferenceTypesAndIndicesBeforeConversion) {
  const FixtureFiles files;
  for (const auto& ids : {Json("1"), Json::array(), Json::array({nullptr}), Json::array({true}),
                        Json::array({1.5}), Json::array({-1}), Json::array({5}),
                        Json::array({std::numeric_limits<uint64_t>::max()})}) {
    SCOPED_TRACE(ids.dump());
    auto source = fixture();
    source["nodes"][0]["extensions"][lod]["ids"] = ids;
    expectRejected(files, std::move(source), "nodes[0]");
  }
  auto source = fixture();
  source["nodes"][0]["extensions"][lod]["ids"] = {1, 1};
  expectRejected(files, std::move(source), "repeated lower level");
  source = fixture();
  source["materials"][0]["extensions"][lod]["ids"] = {0};
  expectRejected(files, std::move(source), "refers to itself", true);
}

TEST(GltfAuthoredLod, RejectsCombinedHierarchyCyclesAndMaterialCycles) {
  const FixtureFiles files;
  auto source = fixture();
  // 0 reaches 2 through LOD, 2 reaches 3 through children, and 3 reaches 0 through LOD.
  source["nodes"][3]["extensions"][lod]["ids"] = {0};
  expectRejected(files, std::move(source), "nodes: contains a level-of-detail cycle");
  source = fixture();
  source["materials"][2]["extensions"][lod]["ids"] = {0};
  expectRejected(files, std::move(source), "materials: contains a level-of-detail cycle");
}

TEST(GltfAuthoredLod, MalformedHintsCannotBecomeAuthoredAfterTinyGltfConversion) {
  const FixtureFiles files;
  for (const auto& values : {Json::array({.5, nullptr, .2, .01}), Json::array({.5, .5, .01}),
                            Json::array({.1, .5, .01}), Json::array({.5, .2, uint64_t{1} << 32}),
                            Json::array({.5, .2, -.01}), Json("invalid")}) {
    SCOPED_TRACE(values.dump());
    auto source = fixture();
    source["nodes"][0]["extras"][hint] = values;
    const auto loaded = gltf::LoadModelWithSource(files.write(std::move(source)));
    const auto catalog = gltf::BuildAuthoredGltfLodCatalog(loaded.gltfModel);
    const auto* node = catalog.nodeChain(0);
    ASSERT_NE(node, nullptr);
    EXPECT_FALSE(node->authoredCoverage);
    EXPECT_EQ(node->minimumCoverage, (std::vector<float>{.25f, .0625f, 0.f}));
    EXPECT_EQ(loaded.gltfModel.nodes[0].extras.Get("app-note").Get<std::string>(), "keep");
  }
}

TEST(GltfAuthoredLod, OmitsDetachedFallbackRootsButRetainsAuthoredStandaloneMembership) {
  const FixtureFiles files;
  auto loaded = gltf::LoadModelWithSource(files.write(fixture()));
  auto& source = loaded.gltfModel;
  const auto catalog = gltf::BuildAuthoredGltfLodCatalog(source);
  EXPECT_FALSE(catalog.isNodeTarget(0));
  EXPECT_TRUE(catalog.isNodeTarget(1));
  EXPECT_TRUE(catalog.isNodeTarget(2));
  EXPECT_FALSE(catalog.isNodeTarget(3));
  auto graph = scene::BuildGltfSceneHierarchy(source, loaded.instancing, std::array<uint32_t, 3>{0, 1, 2},
      glm::mat4(1), {}, scene::GltfHierarchyScope::CompleteAsset);
  ASSERT_EQ(graph.renderableNodes().size(), 5u);
  const auto implicit = scene::BuildGltfSceneCatalog(source);
  ASSERT_EQ(implicit.entries.size(), 1u);
  EXPECT_EQ(implicit.entries[0].sourceRoots, (std::vector<int32_t>{0, 4}));
  const auto active = scene::PlanGltfSceneActivation(implicit, graph, 0);
  graph.setActiveRoots(active.runtimeRoots);
  EXPECT_EQ(graph.renderableNodes().size(), 2u);

  source.scenes.resize(2);
  source.scenes[0].nodes = {0};
  source.scenes[1].nodes = {2, 4};
  const auto explicitScenes = scene::BuildGltfSceneCatalog(source);
  EXPECT_EQ(explicitScenes.entries[1].sourceRoots, (std::vector<int32_t>{2, 4}));
  graph.setActiveRoots(scene::PlanGltfSceneActivation(explicitScenes, graph, 1).runtimeRoots);
  EXPECT_EQ(graph.renderableNodes().size(), 3u);
}

TEST(GltfAuthoredLod, CanonicalRawAndTypedIdentitiesInteroperateWithoutChangingOpaqueMetadata) {
  tinygltf::Model model;
  model.extensionsUsed = {lod};
  model.nodes.resize(3);
  auto& root = model.nodes[0];
  root.extensions[lod] = Value(Value::Object{{"ids", Value(Value::Array{Value(2), Value(1)})},
                                             {"extras", Value(Value::Object{{"visible", Value(false)}})}});
  const std::vector<uint32_t> ids{2, 1};
  EXPECT_EQ(gltf::ReadAuthoredGltfLodIds(root.extensions, root.lods, model.nodes.size()), ids);
  EXPECT_TRUE(root.lods.empty());
  root.lods = {1, 2};
  EXPECT_THROW((void)gltf::BuildAuthoredGltfLodCatalog(model), std::invalid_argument);
  gltf::SetAuthoredGltfLodIds(root.extensions, root.lods, ids);
  EXPECT_EQ(root.lods, (std::vector<int>{2, 1}));
  EXPECT_EQ(gltf::ReadAuthoredGltfLodIds(root.extensions, root.lods, model.nodes.size()), ids);
  EXPECT_TRUE(root.extensions.at(lod).Get("extras").Has("visible"));
  EXPECT_FALSE(root.extensions.at(lod).Get("extras").Get("visible").Get<bool>());
  root.extensions.clear();
  EXPECT_EQ(gltf::ReadAuthoredGltfLodIds(root.extensions, root.lods, model.nodes.size()), ids);
}

} // namespace
