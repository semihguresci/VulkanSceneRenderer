#include "Container/launch/LaunchRequest.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace container::launch {
namespace {

using Words = std::vector<std::string>;

Request request(const Words& words, std::size_t volumes = 0, const FeatureHandler& feature = {}) {
  std::vector<const char*> argv{"test-host"};
  for (const auto& word : words) argv.push_back(word.c_str());
  const auto argc = static_cast<int>(argv.size());
  argv.push_back(nullptr);
  auto result = parse(argc, argv.data(), feature);
  if (volumes) (void)resolveSources(result, {}, volumes);
  return result;
}

void rejects(const Words& words, ErrorKind kind, std::string_view option,
             std::size_t volumes = 0, const FeatureHandler& feature = {}) {
  SCOPED_TRACE(::testing::PrintToString(words));
  try {
    (void)request(words, volumes, feature);
    FAIL() << "Accepted invalid launch arguments";
  } catch (const Error& error) {
    EXPECT_EQ(error.kind, kind) << error.what();
    EXPECT_EQ(error.option, option) << error.what();
    EXPECT_NE(std::string_view(error.what()).find(option), std::string_view::npos) << error.what();
  }
}

TEST(LaunchRequest, LeavesDefaultsToHostAndPreservesAnExplicitlyEmptyModel) {
  EXPECT_EQ(request({}), Request{});
  EXPECT_TRUE(arguments(Request{}).empty());
  const auto empty = request({"--model", ""});
  ASSERT_TRUE(empty.model.has_value());
  EXPECT_TRUE(empty.model->empty());
  EXPECT_EQ(request(arguments(empty)), empty);
  EXPECT_FALSE(request({"--bim-model", "site.ifc"}).model.has_value());
  rejects({"--model", "--hidden"}, ErrorKind::Missing, "--model");
  rejects({"--review-project", ""}, ErrorKind::Missing, "--review-project");
  rejects({"--screenshot", ""}, ErrorKind::Missing, "--screenshot");
}

TEST(LaunchRequest, ExplicitModelReplacesPositionalAndOnlyOnePositionalIsAllowed) {
  const auto mixed = request({"first.ifc", "--model", "new scene.glb", "--bim-model", "site.ifc",
                              "--import-scale", "+1.25", "--bim-import-scale", ".001"});
  EXPECT_EQ(mixed.model, "new scene.glb");
  EXPECT_EQ(mixed.bimModel, "site.ifc");
  EXPECT_EQ(mixed.importScale, 1.25f);
  EXPECT_EQ(mixed.bimImportScale, .001f);
  EXPECT_EQ(request(arguments(mixed)), mixed);
  rejects({"first.glb", "second.glb"}, ErrorKind::Unknown, "second.glb");
  rejects({"--model", "first.glb", "other.ifc"}, ErrorKind::Unknown, "other.ifc");
  for (const auto* path : {"a.Bim", "a.IFC", "folder/a.IfCx", "a.usd", "a.usdA", "a.usdc", "a.USDZ", "a.VDB"})
    EXPECT_TRUE(auxiliaryModel(path)) << path;
  for (const auto* path : {"", "a", "a.gltf", "a.glb", "a.ifc.bak", "a.vdb/folder"})
    EXPECT_FALSE(auxiliaryModel(path)) << path;
}

TEST(LaunchRequest, ProjectSelectionExcludesExplicitSourcesAndSpecializedVolumes) {
  const auto review = request({"--review-project", "old.vsrproject", "--review-recovery-dir", "saved reviews",
                               "--trusted-metadata", "--save-review-project", "copy.vsrproject",
                               "--review-project", "current.vsrproject"});
  EXPECT_EQ(review.reviewProject, "current.vsrproject");
  EXPECT_EQ(review.recoveryDirectory, "saved reviews");
  EXPECT_EQ(review.saveReviewProject, "copy.vsrproject");
  EXPECT_TRUE(review.trustedMetadata);
  EXPECT_EQ(request(arguments(review)), review);
  EXPECT_FALSE(request({}).trustedMetadata);
  rejects({"site.ifc", "--review-project", "r.vsrproject"}, ErrorKind::Conflict, "--review-project");
  rejects({"--review-project", "r.vsrproject", "--bim-model", "site.ifc"}, ErrorKind::Conflict, "--review-project");
  rejects({"--model", "", "--review-project", "r.vsrproject"}, ErrorKind::Conflict, "--review-project");
  rejects({"--review-project", "r.vsrproject"}, ErrorKind::Conflict, "--review-project", 1);
}

TEST(LaunchRequest, NormalizesTechniqueAliasesAndRepeatedSettings) {
  for (const auto* name : {"forward-raster", "forward-rendering", "real-time-rendering", "realtime-rendering", "real-time"}) {
    EXPECT_EQ(findTechnique(name), Technique::ForwardRaster);
    const auto selected = request({"--render-technique", "ray-tracing", "--render-technique", name});
    EXPECT_EQ(selected.technique, Technique::ForwardRaster);
    EXPECT_EQ(request(arguments(selected)), selected);
  }
  EXPECT_EQ(techniqueName(Technique::ForwardRaster), "forward-raster");
  EXPECT_FALSE(findTechnique("missing"));
  rejects({"--render-technique", "missing"}, ErrorKind::Invalid, "--render-technique");
  const auto repeated = request({"--width", "1", "--height", "720", "--taa", "--validation", "--width", "960",
                                 "--no-validation", "--msaa", "3", "--no-taa", "--gltf-variant", "4",
                                 "--gltf-variant", "default"});
  EXPECT_EQ(repeated.width, 960u);
  EXPECT_EQ(repeated.height, 720u);
  EXPECT_EQ(repeated.taa, false);
  EXPECT_EQ(repeated.validation, false);
  EXPECT_EQ(repeated.variant, -1);
  EXPECT_EQ(request(arguments(repeated)), repeated);
}

TEST(LaunchRequest, RejectsPartialNonfiniteAndOutOfRangeNumbersBeforeDispatch) {
  for (const auto* bad : {"0", "-1", "+1", "1.5", "1px", "2147483648", "4294967296"})
    rejects({"--width", bad}, ErrorKind::Invalid, "--width");
  for (const auto* bad : {"nan", "inf", "-inf", "1e5000", "0.5x"})
    rejects({"--fixed-dt", bad}, ErrorKind::Invalid, "--fixed-dt");
  rejects({"--import-scale", "nan"}, ErrorKind::Invalid, "--import-scale");
  rejects({"--frames-in-flight", "0"}, ErrorKind::Invalid, "--frames-in-flight");
  rejects({"--frames-in-flight", "5"}, ErrorKind::Invalid, "--frames-in-flight");
  rejects({"--gltf-scene", "2147483648"}, ErrorKind::Invalid, "--gltf-scene");
  rejects({"--gltf-variant", "2147483648"}, ErrorKind::Invalid, "--gltf-variant");
  rejects({"--warmup-frames", "4294967294"}, ErrorKind::Invalid, "--warmup-frames");
  rejects({"--capture-frame", "4294967295"}, ErrorKind::Invalid, "--capture-frame");
  const auto limits = request({"--frames-in-flight", "4", "--gltf-scene", "2147483647", "--fixed-dt", "-0.5",
                               "--warmup-frames", "4294967293", "--capture-frame", "4294967294"});
  EXPECT_EQ(limits.framesInFlight, 4u);
  EXPECT_EQ(limits.scene, 2147483647u);
  EXPECT_EQ(limits.fixedDt, -0.5f);
  EXPECT_EQ(limits.warmupFrames, 4294967293u);
  EXPECT_EQ(limits.captureFrame, 4294967294u);
  EXPECT_EQ(request(arguments(limits)), limits);
}

TEST(LaunchRequest, DistinguishesHiddenWindowsSensorCaptureAndOffscreenScreenshots) {
  const auto window = request({"--hidden", "--borderless"});
  EXPECT_TRUE(window.hidden && window.borderless);
  EXPECT_FALSE(window.noUi || window.sensorHeadless || window.screenshotOffscreen);
  rejects({"--hidden", "--sensor-headless"}, ErrorKind::Conflict, "--sensor-headless");
  rejects({"--screenshot-offscreen"}, ErrorKind::Conflict, "--screenshot-offscreen");
  rejects({"--screenshot-offscreen", "--screenshot", "out.jpg"}, ErrorKind::Conflict, "--screenshot-offscreen");
  const auto offscreen = request({"--screenshot-offscreen", "--screenshot", "first.png",
                                  "--visual-regression-capture", "final.EXR"});
  EXPECT_EQ(offscreen.screenshot, "final.EXR");
  EXPECT_TRUE(offscreen.screenshotOffscreen);
  EXPECT_FALSE(offscreen.sensorHeadless);
  EXPECT_EQ(request(arguments(offscreen)), offscreen);
  const auto labels = request({"assets.glb", "--sensor-headless", "--write-sensor-gltf-labels", "labels.json"});
  EXPECT_TRUE(labels.sensorHeadless);
  EXPECT_EQ(labels.writeSensorLabels, "labels.json");
  EXPECT_EQ(request(arguments(labels)), labels);
  rejects({"--sensor-camera", "camera.json"}, ErrorKind::Conflict, "--sensor-camera");
  rejects({"--sensor-output", "dataset"}, ErrorKind::Conflict, "--sensor-camera");
  rejects({"--sensor-camera", "camera.json", "--sensor-output", "dataset", "--screenshot", "frame.png"},
          ErrorKind::Conflict, "--sensor-camera");
  rejects({"--sensor-camera", "camera.json", "--sensor-output", "dataset", "--taa"},
          ErrorKind::Conflict, "--sensor-camera");
}

TEST(LaunchRequest, ResolvesHostDefaultsAndRejectsMismatchedSensorProviders) {
  const auto promoted = resolveSources(request({"site.IFC"}), "default.glb");
  EXPECT_TRUE(promoted.promoted);
  EXPECT_EQ(promoted.auxiliary, "site.IFC");
  EXPECT_TRUE(promoted.primary.empty());
  EXPECT_EQ(resolveSources(request({"--bim-model", "site.ifc"}), "default.glb").primary, "default.glb");
  EXPECT_TRUE(resolveSources(request({}), "default.glb", 1).primary.empty());
  EXPECT_TRUE(resolveSources(request({"--review-project", "review.json"}), "default.glb").primary.empty());
  const auto camera = request({"--sensor-camera", "rig.json", "--sensor-output", "out"});
  EXPECT_TRUE(resolveSources(camera, "site.ifc").promoted);
  EXPECT_THROW((void)resolveSources(camera, "default.glb"), Error);
  rejects({"scene.glb", "--sensor-camera", "rig.json", "--sensor-output", "out"},
          ErrorKind::Conflict, "--sensor-gltf-labels");
  rejects({"site.ifc", "--sensor-camera", "rig.json", "--sensor-output", "out", "--sensor-normals"},
          ErrorKind::Conflict, "--sensor-normals");
  rejects({"model.glb", "--bim-model", "site.ifc", "--write-sensor-gltf-labels", "labels.json"},
          ErrorKind::Conflict, "--write-sensor-gltf-labels");
  rejects({"--taa", "--msaa", "4"}, ErrorKind::Conflict, "--msaa");
}

TEST(LaunchRequest, RoundTripsTypedSensorWorkerArgumentsWithoutReadingInputs) {
  Request worker;
  worker.model = "not present/scene.glb";
  worker.scene = 0;
  worker.variant = -1;
  worker.importScale = .001f;
  worker.technique = Technique::DeferredRaster;
  worker.msaa = 1;
  worker.taa = false;
  worker.validation = true;
  worker.sensorCamera = "camera.json";
  worker.sensorLabels = "labels.json";
  worker.sensorOutput = "future dataset";
  worker.sensorPose = "object-pose.json";
  worker.sensorHeadless = true;
  worker.sensorNormals = true;
  EXPECT_EQ(request(arguments(worker)), worker);
  worker.technique = Technique::ForwardRaster;
  EXPECT_THROW((void)arguments(worker), Error);
}

TEST(LaunchRequest, RoundTripsVisualQueueFrameWithoutLosingFloatPrecisionOrFalseOverrides) {
  const auto frame = request({"--model", "scene.gltf", "--import-scale", "1", "--hidden", "--no-ui",
                              "--frames-in-flight", "1", "--width", "1920", "--height", "1080",
                              "--render-technique", "path-tracing", "--fixed-dt", ".016666667",
                              "--warmup-frames", "0", "--capture-frame", "16", "--no-validation",
                              "--msaa", "1", "--no-taa", "--screenshot", "final.png", "--screenshot-viewport"});
  EXPECT_EQ(frame.technique, Technique::PathTracing);
  EXPECT_EQ(frame.fixedDt, .016666667f);
  EXPECT_EQ(frame.warmupFrames, 0u);
  EXPECT_EQ(frame.captureFrame, 16u);
  EXPECT_EQ(frame.validation, false);
  EXPECT_TRUE(frame.hidden && frame.noUi && frame.viewport);
  EXPECT_EQ(request(arguments(frame)), frame);
}

TEST(LaunchRequest, SpecializedHandlerOwnsItsValuesAndCanDeclineUnknownArguments) {
  const Words words{"--width", "320", "--path-restir", "temporal", "--height", "240"};
  Words dispatched;
  const auto handle = [&](std::string_view option, int& index) {
    dispatched.emplace_back(option);
    if (option != "--path-restir") return false;
    EXPECT_EQ(index, 3);
    ++index;
    return true;
  };
  const auto result = request(words, 0, handle);
  EXPECT_EQ(dispatched, Words{"--path-restir"});
  EXPECT_EQ(result.width, 320u);
  EXPECT_EQ(result.height, 240u);
  rejects(words, ErrorKind::Unknown, "--path-restir");
  rejects({"--unknown"}, ErrorKind::Unknown, "--unknown", 0, handle);
  EXPECT_EQ(dispatched.back(), "--unknown");
}

TEST(LaunchRequest, EveryDescriptorDocumentsItsSpellingAndEnforcesItsArity) {
  const auto contract = nlohmann::json::parse(description());
  ASSERT_EQ(contract.at("schema"), "container.renderer-launch-options");
  ASSERT_EQ(contract.at("version"), 1);
  const auto usage = help();
  std::set<std::string> seen;
  for (const auto& option : contract.at("options")) {
    const auto name = option.at("name").get<std::string>();
    SCOPED_TRACE(name);
    const auto text = option.at("help").get<std::string>();
    EXPECT_FALSE(text.empty());
    EXPECT_NE(usage.find(text), std::string::npos);
    EXPECT_FALSE(option.at("defaultOwner").empty());
    const auto arity = option.at("arity").get<int>();
    EXPECT_EQ(arity, option.at("type") == "flag" ? 0 : 1);
    if (name == "--render-technique") {
      for (const auto& value : option.at("choices").get<Words>()) {
        EXPECT_NE(usage.find(value), std::string::npos) << value;
        EXPECT_EQ(request({name, value}).technique, findTechnique(value));
      }
    }
    auto spellings = option.at("aliases").get<Words>();
    spellings.push_back(name);
    for (const auto& spelling : spellings) {
      EXPECT_TRUE(seen.insert(spelling).second) << spelling;
      EXPECT_NE(usage.find(spelling), std::string::npos) << spelling;
      if (arity == 1) rejects({spelling}, ErrorKind::Missing, spelling);
    }
  }
  for (const auto* name : {"--model", "--render-technique", "--visual-regression-capture", "--sensor-headless"})
    EXPECT_TRUE(seen.contains(name)) << name;
}

}  // namespace
}  // namespace container::launch
