#include "Container/renderer/core/ScreenshotCaptureRecorder.h"
#include "Container/renderer/core/SceneDataCapture.h"
#include "Container/utility/SceneGraph.h"
#include "Container/utility/CaptureOutputBundle.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {

using container::renderer::ScreenshotCopyInputs;
using container::renderer::hasScreenshotCopyWork;
using container::util::AtomicFilePublication;
using container::util::CaptureOutputBundle;
using container::util::writeFileAtomically;

namespace fs = std::filesystem;

VkCommandBuffer fakeCommandBuffer() {
  return reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x1));
}

VkImage fakeSwapChainImage() {
  return reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x2));
}

VkBuffer fakeReadbackBuffer() {
  return reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x3));
}

TEST(SceneDataCapture, RasterRowsMapVisibleIdsToTheSubmittedScene) {
  using container::renderer::encodeSceneDataCapture;
  using container::renderer::SceneDataCapturePixel;
  using container::scene::SceneGraph;

  SceneGraph graph;
  const auto first = graph.createNode(glm::mat4(1), 0, true, 0, "Hidden");
  const auto second = graph.createNode(glm::mat4(1), 0, true, 1, "Visible");
  graph.getNode(second)->sourceNodeIndex = 42;
  // Raster row zero deliberately maps to the second scene node.
  const std::array rows{second, first};
  std::array<SceneDataCapturePixel, 2> pixels{{{}, {1, 0, 0, 1, 1}}};
  const auto frame = encodeSceneDataCapture(pixels, 2, 1, rows, graph);
  ASSERT_FALSE(frame.exrBytes().empty());
  const auto lookup = nlohmann::json::parse(frame.lookupJson);
  const auto& objects = lookup.at("objects");
  ASSERT_EQ(objects.size(), 1u);
  EXPECT_EQ(objects[0].at("id"), 1);
  EXPECT_EQ(objects[0].at("graphNode"), second);
  EXPECT_EQ(objects[0].at("sourceNode"), 42);
  EXPECT_EQ(objects[0].at("name"), "Visible");

  pixels[1].objectId = 3;
  EXPECT_THROW((void)encodeSceneDataCapture(pixels, 2, 1, rows, graph), std::runtime_error);
  pixels[1].objectId = 1;
  graph.getNode(second)->retired = true;
  EXPECT_THROW((void)encodeSceneDataCapture(pixels, 2, 1, rows, graph), std::runtime_error);
}

TEST(ScreenshotCaptureRecorderTests, RejectsIncompleteCopyInputs) {
  EXPECT_FALSE(hasScreenshotCopyWork({}));
  EXPECT_FALSE(hasScreenshotCopyWork({.commandBuffer = fakeCommandBuffer(),
                                      .sourceImage = fakeSwapChainImage(),
                                      .readbackBuffer = fakeReadbackBuffer(),
                                      .extent = {0u, 16u}}));
  EXPECT_FALSE(hasScreenshotCopyWork({.commandBuffer = fakeCommandBuffer(),
                                      .sourceImage = fakeSwapChainImage(),
                                      .readbackBuffer = fakeReadbackBuffer(),
                                      .extent = {16u, 0u}}));
  EXPECT_FALSE(hasScreenshotCopyWork({.commandBuffer = fakeCommandBuffer(),
                                      .sourceImage = VK_NULL_HANDLE,
                                      .readbackBuffer = fakeReadbackBuffer(),
                                      .extent = {16u, 16u}}));
}

TEST(ScreenshotCaptureRecorderTests, AcceptsCompleteCopyInputs) {
  const ScreenshotCopyInputs inputs{.commandBuffer = fakeCommandBuffer(),
                                    .sourceImage = fakeSwapChainImage(),
                                    .readbackBuffer = fakeReadbackBuffer(),
                                    .extent = {1280u, 720u}};
  EXPECT_TRUE(hasScreenshotCopyWork(inputs));
}

std::string readBytes(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class ScreenshotPublicationTests : public testing::Test {
protected:
  void SetUp() override {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = fs::temp_directory_path() / ("container-screenshot-publish-" + std::to_string(stamp));
    ASSERT_TRUE(fs::create_directory(directory));
    root = directory;
    image = root / "capture.png";
    sidecar = root / "capture.png.capture.json";
  }

  void TearDown() override {
    if (!root.empty()) {
      std::error_code error;
      fs::remove_all(root, error);
    }
  }

  auto stageSidecar(const CaptureOutputBundle& bundle, std::string_view contents) const {
    auto staged = bundle.stagedImage();
    staged += ".capture.json";
    writeFileAtomically(staged, contents);
    return std::array{std::pair{staged, sidecar}};
  }

  fs::path root;
  fs::path image;
  fs::path sidecar;
};

TEST_F(ScreenshotPublicationTests, CreateNewPreservesExistingSidecarWithoutPublishingImage) {
  writeFileAtomically(sidecar, "existing sidecar");
  CaptureOutputBundle bundle(image, "screenshot");
  writeFileAtomically(bundle.stagedImage(), "new image");
  const auto companions = stageSidecar(bundle, "new sidecar");

  EXPECT_THROW(bundle.publish(companions, AtomicFilePublication::CreateNew), std::runtime_error);
  EXPECT_EQ(readBytes(sidecar), "existing sidecar");
  EXPECT_FALSE(fs::exists(image));
}

TEST_F(ScreenshotPublicationTests, CreateNewPublishesFreshPairAndRejectsDuplicate) {
  {
    CaptureOutputBundle bundle(image, "screenshot");
    writeFileAtomically(bundle.stagedImage(), "first image");
    const auto companions = stageSidecar(bundle, "first sidecar");
    bundle.publish(companions, AtomicFilePublication::CreateNew);
  }
  EXPECT_EQ(readBytes(image), "first image");
  EXPECT_EQ(readBytes(sidecar), "first sidecar");

  CaptureOutputBundle duplicate(image, "screenshot");
  writeFileAtomically(duplicate.stagedImage(), "duplicate image");
  const auto companions = stageSidecar(duplicate, "duplicate sidecar");
  EXPECT_THROW(duplicate.publish(companions, AtomicFilePublication::CreateNew), std::runtime_error);
  EXPECT_EQ(readBytes(image), "first image");
  EXPECT_EQ(readBytes(sidecar), "first sidecar");
}

TEST_F(ScreenshotPublicationTests, CreateNewRemovesNewSidecarWhenImagePublicationFails) {
  {
    CaptureOutputBundle bundle(image, "screenshot");
    // The valid staged sidecar is published first, then the absent image fails.
    const auto companions = stageSidecar(bundle, "uncommitted sidecar");
    EXPECT_THROW(bundle.publish(companions, AtomicFilePublication::CreateNew), std::runtime_error);
    EXPECT_FALSE(fs::exists(sidecar));
    EXPECT_FALSE(fs::exists(image));
  }
  EXPECT_TRUE(fs::is_empty(root));
}

TEST_F(ScreenshotPublicationTests, ReplaceExistingRestoresPriorPairWhenImagePublicationFails) {
  writeFileAtomically(image, "previous image");
  writeFileAtomically(sidecar, "previous sidecar");

  CaptureOutputBundle bundle(image, "screenshot");
  const auto companions = stageSidecar(bundle, "uncommitted sidecar");
  EXPECT_THROW(bundle.publish(companions), std::runtime_error);
  EXPECT_EQ(readBytes(image), "previous image");
  EXPECT_EQ(readBytes(sidecar), "previous sidecar");
}

}  // namespace
