#include "Container/robotics/GltfSensorLabels.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace container::robotics;
constexpr std::string_view kFixture = R"({
  "schema": "container.gltf-sensor-labels",
  "version": 1,
  "backgroundId": 0,
  "source": {
    "primary": {
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "byteSize": 2474
    },
    "dependencies": [
      {
        "path": "textures/part.png",
        "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
        "byteSize": 717
      },
      {
        "path": "../common/part.bin",
        "sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
        "byteSize": 605
      }
    ],
    "metersPerSourceUnit": 0.001,
    "sceneIndex": 2
  },
  "classes": [
    {"semanticId": 4294967295, "name": "Occluder"},
    {"semanticId": 16777219, "name": "Bracket"}
  ],
  "instances": [
    {"nodeIndex": 7, "instanceIndex": 1, "instanceId": 4294967295, "semanticId": 16777219},
    {"nodeIndex": 4, "instanceIndex": null, "instanceId": 16777221, "semanticId": 4294967295},
    {"nodeIndex": 7, "instanceIndex": 0, "instanceId": 16777220, "semanticId": 16777219},
    {"nodeIndex": 8, "instanceId": 5, "semanticId": 16777219}
  ]
})";

std::string edit(std::string_view oldText, std::string_view newText, std::string_view input = kFixture) {
  std::string result(input);
  const auto location = result.find(oldText);
  if (location == std::string::npos) throw std::logic_error("test fixture text unavailable");
  result.replace(location, oldText.size(), newText);
  return result;
}

template<class F>
void expectInvalid(F action, std::string_view diagnostic) {
  try {
    action();
    FAIL() << "expected invalid_argument containing " << diagnostic;
  } catch (const std::invalid_argument& error) {
    EXPECT_NE(std::string_view(error.what()).find(diagnostic), std::string_view::npos) << error.what();
  }
}

TEST(GltfSensorLabels, KeepsAuthoredNodeAndOptionalInstancingRowDistinct) {
  const auto labels = parseGltfSensorLabels(kFixture);
  EXPECT_EQ(labels.metersPerSourceUnit, .001);
  EXPECT_EQ(labels.sceneIndex, 2u);
  EXPECT_EQ(labels.source.primary.digest, std::string(64, 'a'));
  EXPECT_EQ(labels.source.dependencies.front().relativePath.generic_string(), "../common/part.bin");
  ASSERT_EQ(labels.classes.size(), 2u);
  EXPECT_EQ(labels.classes.front().semanticId, 16'777'219u);
  EXPECT_EQ(labels.classes.front().name, "Bracket");
  EXPECT_EQ(labels.classes.back().semanticId, UINT32_MAX);

  const auto* first = findGltfSensorInstance(labels, {7, 0});
  const auto* second = findGltfSensorInstance(labels, {7, 1});
  const auto* plain = findGltfSensorInstance(labels, {4, std::nullopt});
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(plain, nullptr);
  EXPECT_EQ(first->instanceId, 16'777'220u);
  EXPECT_EQ(second->instanceId, UINT32_MAX);
  EXPECT_EQ(first->semanticId, second->semanticId);
  EXPECT_EQ(plain->semanticId, UINT32_MAX);
  EXPECT_NE(findGltfSensorInstance(labels, {8, std::nullopt}), nullptr);
  EXPECT_EQ(findGltfSensorInstance(labels, {4, 0}), nullptr);
  EXPECT_EQ(findGltfSensorInstance(labels, {7, std::nullopt}), nullptr);
  EXPECT_EQ(findGltfSensorInstance(labels, {7, 2}), nullptr);
}

TEST(GltfSensorLabels, CanonicalSerializationIsDeterministicAndRoundsTripsFullUint) {
  const auto labels = parseGltfSensorLabels(kFixture);
  auto reordered = labels;
  std::ranges::reverse(reordered.classes);
  std::ranges::reverse(reordered.instances);
  std::ranges::reverse(reordered.source.dependencies);
  const auto serialized = serializeGltfSensorLabelManifest(labels);
  EXPECT_EQ(serializeGltfSensorLabelManifest(reordered), serialized);
  EXPECT_EQ(parseGltfSensorLabels(serialized), labels);
  EXPECT_EQ(nlohmann::json::parse(serialized)["source"], gltfSensorLabelSourceJson(reordered));
}

TEST(GltfSensorLabels, DetectsStaleSourceBytesScaleAndScene) {
  const auto labels = parseGltfSensorLabels(kFixture);
  auto loaded = labels.source;
  std::ranges::reverse(loaded.dependencies);
  EXPECT_NO_THROW(validateGltfSensorLabelsSource(labels, loaded, .001f, 2));

  auto modified = loaded;
  modified.primary.digest = std::string(64, 'd');
  expectInvalid([&] { validateGltfSensorLabelsSource(labels, modified, .001f, 2); }, "stale: the primary");
  modified = loaded;
  modified.dependencies.front().fingerprint.digest = std::string(64, 'd');
  expectInvalid([&] { validateGltfSensorLabelsSource(labels, modified, .001f, 2); }, "stale: external dependency");
  modified = loaded;
  modified.dependencies.front().fingerprint.byteSize += 1;
  expectInvalid([&] { validateGltfSensorLabelsSource(labels, modified, .001f, 2); }, "stale: external dependency");
  modified = loaded;
  modified.dependencies.pop_back();
  expectInvalid([&] { validateGltfSensorLabelsSource(labels, modified, .001f, 2); }, "stale: the external dependency inventory");
  expectInvalid([&] { validateGltfSensorLabelsSource(labels, loaded, .002f, 2); }, "stale: metersPerSourceUnit");
  expectInvalid([&] { validateGltfSensorLabelsSource(labels, loaded, .001f, 1); }, "stale: the selected glTF scene");
}

TEST(GltfSensorLabels, RejectsAmbiguousAndOutOfRangeLabels) {
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"instanceId\": 4294967295", "\"instanceId\": 4294967296")); },
                "unsigned integer in range");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"instanceId\": 4294967295", "\"instanceId\": 16777220")); },
                "instance IDs must be positive and unique");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"instanceIndex\": 1", "\"instanceIndex\": 0")); },
                "duplicate authored");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"instanceIndex\": 1", "\"instanceIndex\": null")); },
                "both ordinary and instanced");
  expectInvalid([] { (void)parseGltfSensorLabels(edit(
      "\"instanceId\": 5, \"semanticId\": 16777219", "\"instanceId\": 5, \"semanticId\": 7")); },
                "undefined semantic class");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"name\": \"Occluder\"", "\"name\": \"Bracket\"")); },
                "class names must be nonblank and unique");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"instanceId\": 5", "\"instanceId\": 0")); },
                "instance IDs must be positive");
}

TEST(GltfSensorLabels, RejectsUnsafePathsDuplicateFieldsAndExcessiveInput) {
  expectInvalid([] { (void)parseGltfSensorLabels(edit("textures/part.png", "C:/part.png")); }, "relative file path");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("textures/part.png", "/part.png")); }, "relative file path");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("textures/part.png", "../common/./part.bin")); },
                "duplicate source dependency path");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"instanceIndex\": 1", "\"instanceIndex\": 1, \"instanceIndex\": null")); },
                "duplicate JSON field");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"sceneIndex\": 2", "\"sceneIndex\": 2, \"importScale\": 1")); },
                "unknown field source.importScale");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"metersPerSourceUnit\": 0.001", "\"metersPerSourceUnit\": true")); },
                "must be a number");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"metersPerSourceUnit\": 0.001", "\"metersPerSourceUnit\": 0")); },
                "must be positive");
  expectInvalid([] { (void)parseGltfSensorLabels(edit("\"version\": 1", "\"version\": 2")); }, "unsupported schema or version");
  expectInvalid([] { (void)parseGltfSensorLabels(std::string(32, '[') + std::string(32, ']')); }, "nesting or event limit");
  expectInvalid([] { (void)parseGltfSensorLabels(std::string(16u * 1024u * 1024u + 1u, ' ')); }, "JSON size");
}

} // namespace
