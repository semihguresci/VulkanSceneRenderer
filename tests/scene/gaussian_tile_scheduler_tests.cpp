#include "Container/scene/GaussianTileScheduler.h"

#include <gtest/gtest.h>

#include <limits>
#include <vector>

namespace {

using namespace container::scene;

constexpr uint64_t fullHeadroom = std::numeric_limits<uint64_t>::max();

std::vector<GaussianTileNode> tiles(double center = 0.0) {
  return {
      {{center - 8, -2, -2}, {center + 8, 2, 2}, 1, 24, 12, {1, 2}},
      {{center - 7, -1, -1}, {center - 1, 1, 1}, 0, 40, 20, {}},
      {{center + 1, -1, -1}, {center + 7, 1, 1}, 0, 40, 20, {}},
  };
}

GaussianTileView view(double center = 0.0, double halfWidth = 9.0) {
  GaussianTileView result;
  result.viewFromSite = glm::lookAtRH(glm::dvec3(center, 0, 10), glm::dvec3(center, 0, 0), glm::dvec3(0, 1, 0));
  result.projection = glm::orthoRH_ZO(-halfWidth, halfWidth, -4.0, 4.0, 100.0, 0.1);
  result.viewport = {1440, 640};
  return result;
}

TEST(GaussianTileScheduler, SharesAvailableMemoryWithoutChargingResidentAndRetiringTilesTwice) {
  constexpr uint64_t mib = 1024 * 1024;
  const GaussianTileMemory memory{8192 * mib, 2300 * mib};
  EXPECT_EQ(memory.requestBytes(800 * mib, 100 * mib), 2200 * mib);
  EXPECT_EQ(memory.requestBytes(8191 * mib, 0), mib);
  EXPECT_EQ(memory.requestBytes(8193 * mib, 0), 0u);
  EXPECT_EQ(memory.requestBytes(3000 * mib, 2500 * mib), 0u);
  EXPECT_EQ(GaussianTileMemory{}.requestBytes(0, 0), 0u);
}

TEST(GaussianTileScheduler, PublishesOnlyCompleteVisibleReplacement) {
  GaussianTileScheduler scheduler(tiles(), 0, {.gpuBytes = 104});
  const auto eye = view();
  auto frame = scheduler.update(eye, 2, fullHeadroom);
  EXPECT_TRUE(frame.draws.empty());
  ASSERT_EQ(frame.requests, (std::vector<uint32_t>{0}));
  EXPECT_FALSE(scheduler.canPublish(0, 25));
  ASSERT_TRUE(scheduler.publish(0, 24));

  frame = scheduler.update(eye, 2, fullHeadroom);
  EXPECT_EQ(frame.draws, (std::vector<uint32_t>{0}));
  ASSERT_EQ(frame.requests, (std::vector<uint32_t>{1, 2}));
  ASSERT_TRUE(scheduler.publish(2, 36));
  EXPECT_EQ(scheduler.update(eye, 0, 0).draws, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(1, 37));
  EXPECT_EQ(scheduler.update(eye, 0, 0).draws, (std::vector<uint32_t>{1, 2}));
  EXPECT_EQ(scheduler.stats().peakAccountedGpuBytes, 104u);
  EXPECT_EQ(scheduler.stats().accountedGpuBytes(), 97u);

  auto overview = eye;
  overview.pixelError = 100.0;
  EXPECT_EQ(scheduler.update(overview, 0, 0).draws, (std::vector<uint32_t>{0}));
}

TEST(GaussianTileScheduler, PerspectiveFlightUsesProjectedErrorAndHysteresis) {
  GaussianTileScheduler scheduler(tiles(), 0, {.gpuBytes = 104});
  auto camera = view();
  camera.projection = glm::perspectiveRH_ZO(glm::radians(60.0), 1.0, 10000.0, 0.1);
  camera.viewport = {640, 640};
  camera.pixelError = 3;
  const auto flyTo = [&](double distance) {
    camera.viewFromSite = glm::lookAtRH(glm::dvec3(0, 0, distance), glm::dvec3(0, 0, 0), glm::dvec3(0, 1, 0));
    return scheduler.update(camera, 2, fullHeadroom);
  };

  ASSERT_EQ(flyTo(800).requests, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(0, 24));
  EXPECT_EQ(flyTo(205).draws, (std::vector<uint32_t>{0}));
  ASSERT_EQ(flyTo(55).requests, (std::vector<uint32_t>{1, 2}));
  ASSERT_TRUE(scheduler.publish(1, 40));
  ASSERT_TRUE(scheduler.publish(2, 40));
  EXPECT_EQ(flyTo(205).draws, (std::vector<uint32_t>{1, 2}));
  EXPECT_EQ(flyTo(800).draws, (std::vector<uint32_t>{0}));
}

TEST(GaussianTileScheduler, RequiresRoomForTheWholeSiblingGroup) {
  GaussianTileScheduler scheduler(tiles(), 0, {.gpuBytes = 103});
  const auto eye = view();
  EXPECT_TRUE(scheduler.update(eye, 1, 23).requests.empty());
  ASSERT_EQ(scheduler.update(eye, 1, 24).requests, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(0, 24));
  const auto frame = scheduler.update(eye, 2, fullHeadroom);
  EXPECT_EQ(frame.draws, (std::vector<uint32_t>{0}));
  EXPECT_TRUE(frame.requests.empty());
  EXPECT_EQ(scheduler.stats().budgetLimitedGroups, 1u);
  EXPECT_EQ(scheduler.stats().pendingGpuBytes, 0u);
}

TEST(GaussianTileScheduler, LimitsConcurrentEncodedBytesAndSharedAdmissions) {
  GaussianTileScheduler scheduler(tiles(), 0,
      {.gpuBytes = 104, .pendingEncodedBytes = 30, .maxPendingRequests = 2});
  const auto eye = view();
  ASSERT_EQ(scheduler.update(eye, 1, 24).requests, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(0, 24));
  EXPECT_TRUE(scheduler.update(eye, 2, 79).requests.empty());
  ASSERT_EQ(scheduler.update(eye, 2, 80).requests, (std::vector<uint32_t>{1}));
  EXPECT_EQ(scheduler.stats().pendingEncodedBytes, 20u);
  EXPECT_TRUE(scheduler.update(eye, 2, 40).requests.empty());
  ASSERT_TRUE(scheduler.publish(1, 40));
  ASSERT_EQ(scheduler.update(eye, 2, 40).requests, (std::vector<uint32_t>{2}));
  ASSERT_TRUE(scheduler.cancel(2));
  EXPECT_EQ(scheduler.stats().pendingEncodedBytes, 0u);
  EXPECT_EQ(scheduler.stats().pendingRequests, 0u);
}

TEST(GaussianTileScheduler, KeepsFenceRetirementsChargedUntilRelease) {
  GaussianTileScheduler scheduler(tiles(1e9), 0, {.gpuBytes = 64});
  const auto west = view(1e9 - 4.0, 2.0);
  const auto east = view(1e9 + 4.0, 2.0);
  ASSERT_EQ(scheduler.update(west, 1, 64).requests, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(0, 24));
  ASSERT_EQ(scheduler.update(west, 1, 40).requests, (std::vector<uint32_t>{1}));
  ASSERT_TRUE(scheduler.publish(1, 40));
  EXPECT_EQ(scheduler.update(west, 0, 0).draws, (std::vector<uint32_t>{1}));

  auto frame = scheduler.update(east, 1, 0);
  EXPECT_EQ(frame.draws, (std::vector<uint32_t>{0}));
  EXPECT_EQ(frame.evictions, (std::vector<uint32_t>{1}));
  EXPECT_TRUE(frame.requests.empty());
  EXPECT_EQ(scheduler.stats().retiringGpuBytes, 40u);
  EXPECT_EQ(scheduler.stats().accountedGpuBytes(), 64u);
  EXPECT_TRUE(scheduler.update(east, 1, 0).requests.empty());
  ASSERT_TRUE(scheduler.release(1));
  EXPECT_EQ(scheduler.update(east, 1, 40).requests, (std::vector<uint32_t>{2}));
}

TEST(GaussianTileScheduler, FailedSiblingKeepsParentWithoutRepeatedWork) {
  GaussianTileScheduler scheduler(tiles(), 0, {.gpuBytes = 104});
  const auto eye = view();
  ASSERT_EQ(scheduler.update(eye, 1, 24).requests, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(0, 24));
  ASSERT_EQ(scheduler.update(eye, 2, 80).requests, (std::vector<uint32_t>{1, 2}));
  ASSERT_TRUE(scheduler.publish(1, 40));
  ASSERT_TRUE(scheduler.fail(2, GaussianTileState::Corrupt));
  const auto frame = scheduler.update(eye, 2, 40);
  EXPECT_EQ(frame.draws, (std::vector<uint32_t>{0}));
  EXPECT_TRUE(frame.requests.empty());
  EXPECT_EQ(scheduler.stats().corruptTiles, 1u);
  EXPECT_EQ(scheduler.stats().pendingGpuBytes, 0u);
  scheduler.retryFailed();
  EXPECT_EQ(scheduler.stats().corruptTiles, 0u);
  EXPECT_EQ(scheduler.update(eye, 1, 40).requests, (std::vector<uint32_t>{2}));
}

TEST(GaussianTileScheduler, HiddenTreeStopsDrawingAndEventuallyFreesCachedContent) {
  GaussianTileScheduler scheduler(tiles(), 0, {.gpuBytes = 104, .cacheUpdates = 1});
  auto eye = view();
  ASSERT_EQ(scheduler.update(eye, 1, 24).requests, (std::vector<uint32_t>{0}));
  ASSERT_TRUE(scheduler.publish(0, 24));
  eye.visible = false;
  auto frame = scheduler.update(eye, 0, 0);
  EXPECT_TRUE(frame.draws.empty());
  EXPECT_TRUE(frame.evictions.empty());
  frame = scheduler.update(eye, 0, 0);
  EXPECT_EQ(frame.evictions, (std::vector<uint32_t>{0}));
  EXPECT_TRUE(frame.requests.empty());
  ASSERT_TRUE(scheduler.release(0));
  EXPECT_EQ(scheduler.stats().accountedGpuBytes(), 0u);
}

} // namespace
