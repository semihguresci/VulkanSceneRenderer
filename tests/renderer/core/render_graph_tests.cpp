#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderGraph.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <vector>

namespace {

using container::renderer::FrameRecordParams;
using container::renderer::RenderGraph;
using container::renderer::RenderPassExecutionHooks;
using container::renderer::RenderPassId;
using container::renderer::RenderPassNode;
using container::renderer::RenderPassReadiness;
using container::renderer::RenderPassSkipReason;
using container::renderer::RenderResourceId;

RenderPassNode::RecordFn recordPass(std::vector<RenderPassId> &recorded,
                                    RenderPassId id) {
  return [&recorded, id](VkCommandBuffer, const FrameRecordParams &) {
    recorded.push_back(id);
  };
}

RenderPassNode::RecordFn noopRecord() {
  return [](VkCommandBuffer, const FrameRecordParams &) {};
}

RenderPassReadiness notNeeded() {
  RenderPassReadiness readiness{};
  readiness.ready = false;
  readiness.skipReason = RenderPassSkipReason::NotNeeded;
  return readiness;
}

std::vector<RenderPassId> execute(RenderGraph &graph, const FrameRecordParams& params = {}) {
  std::vector<RenderPassId> recorded;
  for (const auto &pass : graph.passes()) {
    const RenderPassId id = pass.id;
    graph.setPassRecord(id, recordPass(recorded, id));
  }

  graph.execute(VK_NULL_HANDLE, params);
  return recorded;
}

size_t executionPosition(const RenderGraph &graph, RenderPassId id) {
  const auto order = graph.executionPassIds();
  for (size_t i = 0; i < order.size(); ++i) {
    if (order[i] == id)
      return i;
  }
  return order.size();
}

bool activeContains(const RenderGraph &graph, RenderPassId id) {
  const auto order = graph.activeExecutionPassIds();
  return std::ranges::find(order, id) != order.end();
}

bool resourceSpanContains(std::span<const RenderResourceId> resources,
                          RenderResourceId id) {
  return std::ranges::find(resources, id) != resources.end();
}

bool passSpanContains(std::span<const RenderPassId> passes, RenderPassId id) {
  return std::ranges::find(passes, id) != passes.end();
}

bool setDdgiResourceAccess(RenderGraph &graph, RenderPassId id) {
  switch (id) {
  case RenderPassId::RaySceneBuild:
    return graph.setPassResourceAccess(id, {}, {},
                                       {RenderResourceId::RayScene});
  case RenderPassId::DdgiTrace:
    return graph.setPassResourceAccess(id, {RenderResourceId::RayScene}, {},
                                       {RenderResourceId::DdgiRays});
  case RenderPassId::DdgiUpdate:
    return graph.setPassResourceAccess(id, {RenderResourceId::DdgiRays}, {},
                                       {RenderResourceId::DdgiIrradiance});
  case RenderPassId::Lighting:
    return graph.setPassResourceAccess(id, {},
                                       {RenderResourceId::DdgiIrradiance}, {});
  default:
    return false;
  }
}

const container::renderer::RenderPassExecutionStatus *statusFor(
    std::span<const container::renderer::RenderPassExecutionStatus> statuses,
    RenderPassId id) {
  const auto it = std::ranges::find_if(
      statuses, [&](const auto &status) { return status.id == id; });
  return it == statuses.end() ? nullptr : &*it;
}

const container::renderer::RenderPassExecutionStatus *
statusFor(const RenderGraph &graph, RenderPassId id) {
  return statusFor(graph.executionStatuses(), id);
}

} // namespace

TEST(RenderGraphTests, CompileOrdersPassesByScheduleDependency) {
  RenderGraph graph;
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());

  graph.compile();

  const auto order = graph.executionPassIds();
  ASSERT_EQ(order.size(), 2u);
  EXPECT_EQ(order[0], RenderPassId::FrustumCull);
  EXPECT_EQ(order[1], RenderPassId::DepthPrepass);
}

TEST(RenderGraphTests, AddPassRejectsInvalidPassId) {
  RenderGraph graph;

  EXPECT_THROW(graph.addPass(RenderPassId::Invalid, {}, noopRecord()),
               std::runtime_error);
  EXPECT_EQ(graph.passCount(), 0u);
}

TEST(RenderGraphTests, AddPassRejectsInvalidScheduleDependency) {
  RenderGraph graph;

  EXPECT_THROW(graph.addPass(RenderPassId::DepthPrepass,
                             {RenderPassId::Invalid}, noopRecord()),
               std::runtime_error);
  EXPECT_EQ(graph.passCount(), 0u);
}

TEST(RenderGraphTests, AddPassRejectsDuplicateScheduleDependency) {
  RenderGraph graph;

  EXPECT_THROW(
      graph.addPass(RenderPassId::DepthPrepass,
                    {RenderPassId::FrustumCull, RenderPassId::FrustumCull},
                    noopRecord()),
      std::runtime_error);
  EXPECT_EQ(graph.passCount(), 0u);
}

TEST(RenderGraphTests, FindPassUsesStablePassId) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());

  const RenderPassNode *pass = graph.findPass(RenderPassId::FrustumCull);
  ASSERT_NE(pass, nullptr);
  EXPECT_EQ(pass->id, RenderPassId::FrustumCull);
  EXPECT_EQ(graph.findPass(RenderPassId::PostProcess), nullptr);
}

TEST(RenderGraphTests, ExecutionPassIdsAreClearedWithGraph) {
  RenderGraph graph;
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());

  graph.compile();
  ASSERT_EQ(graph.executionPassIds().size(), 2u);

  graph.clear();

  EXPECT_TRUE(graph.executionPassIds().empty());
  EXPECT_TRUE(graph.activeExecutionPassIds().empty());
}

TEST(RenderGraphTests, ActiveExecutionPassIdsRefreshAfterToggleChange) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());
  graph.addPass(RenderPassId::HiZGenerate, {RenderPassId::DepthPrepass},
                noopRecord());

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::HiZGenerate, false));
  EXPECT_FALSE(activeContains(graph, RenderPassId::HiZGenerate));

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::HiZGenerate, true));
  EXPECT_TRUE(activeContains(graph, RenderPassId::HiZGenerate));
}

TEST(RenderGraphTests, DebugModelReportsPassStatusWithoutUiCoupling) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::HiZGenerate, {}, noopRecord());
  ASSERT_TRUE(
      graph.setPassResourceAccess(RenderPassId::HiZGenerate, {}, {}, {}));
  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::HiZGenerate, false));

  const container::renderer::RenderGraphDebugModel debugModel =
      graph.debugModel();

  ASSERT_EQ(debugModel.passes.size(), 2u);
  EXPECT_EQ(debugModel.passes[0].passName, "FrustumCull");
  EXPECT_TRUE(debugModel.passes[0].enabled);
  EXPECT_TRUE(debugModel.passes[0].active);
  EXPECT_EQ(debugModel.passes[0].skipReason, "active");
  EXPECT_EQ(debugModel.passes[1].passName, "HiZGenerate");
  EXPECT_FALSE(debugModel.passes[1].enabled);
  EXPECT_FALSE(debugModel.passes[1].active);
  EXPECT_EQ(debugModel.passes[1].skipReason, "disabled");
}

TEST(RenderGraphTests, ExecuteSkipsPassWhenRequiredDependencyIsDisabled) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());
  graph.addPass(RenderPassId::HiZGenerate, {RenderPassId::DepthPrepass},
                noopRecord());
  graph.addPass(RenderPassId::OcclusionCull,
                {RenderPassId::FrustumCull, RenderPassId::HiZGenerate},
                noopRecord());

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::HiZGenerate, false));

  const std::vector<RenderPassId> recorded = execute(graph);

  const std::vector<RenderPassId> expected = {
      RenderPassId::FrustumCull,
      RenderPassId::DepthPrepass,
  };
  EXPECT_EQ(recorded, expected);
}

TEST(RenderGraphTests, DisabledScheduleOnlyDependencyDoesNotSkipProtectedPass) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::FrustumCull, false));

  const std::vector<RenderPassId> recorded = execute(graph);

  const std::vector<RenderPassId> expected = {
      RenderPassId::DepthPrepass,
  };
  EXPECT_EQ(recorded, expected);
}

TEST(RenderGraphTests, CompileThrowsForMissingScheduleDependency) {
  RenderGraph graph;
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());

  EXPECT_THROW(graph.compile(), std::runtime_error);
}

TEST(RenderGraphTests, CompileThrowsForDependencyCycle) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {RenderPassId::DepthPrepass},
                noopRecord());
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());

  EXPECT_THROW(graph.compile(), std::runtime_error);
}

TEST(RenderGraphTests, CompileBuildsResourceEdgesFromPriorWriters) {
  RenderGraph graph;
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::HiZGenerate, {RenderPassId::DepthPrepass},
                noopRecord());

  graph.compile();

  const auto edges = graph.resourceEdges();
  const auto depthToHiz = std::ranges::find_if(edges, [](const auto &edge) {
    return edge.resource == RenderResourceId::SceneDepth &&
           edge.writer == RenderPassId::DepthPrepass &&
           edge.reader == RenderPassId::HiZGenerate;
  });

  EXPECT_NE(depthToHiz, edges.end());
}

TEST(RenderGraphTests,
     ActiveExecutionSkipsRequiredResourceConsumerWhenWriterDisabled) {
  RenderGraph graph;
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::HiZGenerate, {RenderPassId::DepthPrepass},
                noopRecord());

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::DepthPrepass, false));

  EXPECT_FALSE(activeContains(graph, RenderPassId::DepthPrepass));
  EXPECT_FALSE(activeContains(graph, RenderPassId::HiZGenerate));

  const auto *status = statusFor(graph, RenderPassId::HiZGenerate);
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->skipReason, RenderPassSkipReason::MissingPassDependency);
  EXPECT_EQ(status->blockingPass, RenderPassId::DepthPrepass);
}

TEST(RenderGraphTests,
     ActiveExecutionKeepsConsumerWithOnlyDisabledOptionalRead) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::FrustumCull, false));

  EXPECT_FALSE(activeContains(graph, RenderPassId::FrustumCull));
  EXPECT_TRUE(activeContains(graph, RenderPassId::DepthPrepass));

  const auto *status = statusFor(graph, RenderPassId::DepthPrepass);
  ASSERT_NE(status, nullptr);
  EXPECT_TRUE(status->active);
  EXPECT_EQ(status->skipReason, RenderPassSkipReason::None);
}

TEST(RenderGraphTests, ExecutionStatusReportsMissingRequiredResource) {
  RenderGraph graph;
  graph.addPass(RenderPassId::Bloom, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Bloom, {}, {},
                                          {RenderResourceId::BloomTexture}));

  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {RenderResourceId::BloomTexture}, {}, {}));

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::Bloom, false));

  const auto *status = statusFor(graph, RenderPassId::FrustumCull);
  ASSERT_NE(status, nullptr);
  EXPECT_FALSE(status->active);
  EXPECT_EQ(status->skipReason, RenderPassSkipReason::MissingResource);
  EXPECT_EQ(status->blockingResource, RenderResourceId::BloomTexture);
}

TEST(RenderGraphTests, SetPassResourceAccessRejectsInvalidResources) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {}, {}, {RenderResourceId::FrustumCullDraws}));

  EXPECT_THROW(graph.setPassResourceAccess(RenderPassId::FrustumCull,
                                           {RenderResourceId::Invalid}, {}, {}),
               std::runtime_error);
  EXPECT_THROW(graph.setPassResourceAccess(RenderPassId::FrustumCull, {},
                                           {RenderResourceId::Invalid}, {}),
               std::runtime_error);
  EXPECT_THROW(graph.setPassResourceAccess(RenderPassId::FrustumCull, {}, {},
                                           {RenderResourceId::Invalid}),
               std::runtime_error);
  EXPECT_THROW(graph.setPassResourceAccess(RenderPassId::FrustumCull,
                                           {RenderResourceId::BloomTexture,
                                            RenderResourceId::BloomTexture},
                                           {}, {}),
               std::runtime_error);
  EXPECT_THROW(graph.setPassResourceAccess(RenderPassId::FrustumCull, {},
                                           {RenderResourceId::BloomTexture,
                                            RenderResourceId::BloomTexture},
                                           {}),
               std::runtime_error);
  EXPECT_THROW(
      graph.setPassResourceAccess(RenderPassId::FrustumCull, {}, {},
                                  {RenderResourceId::FrustumCullDraws,
                                   RenderResourceId::FrustumCullDraws}),
      std::runtime_error);
  EXPECT_THROW(graph.setPassResourceAccess(
                   RenderPassId::FrustumCull, {RenderResourceId::BloomTexture},
                   {RenderResourceId::BloomTexture}, {}),
               std::runtime_error);

  const auto *pass = graph.findPass(RenderPassId::FrustumCull);
  ASSERT_NE(pass, nullptr);
  EXPECT_TRUE(pass->reads.empty());
  EXPECT_TRUE(pass->optionalReads.empty());
  ASSERT_EQ(pass->writes.size(), 1u);
  EXPECT_EQ(pass->writes.front(), RenderResourceId::FrustumCullDraws);
}

TEST(RenderGraphTests, AddPassCopiesDefaultTransitionMetadata) {
  RenderGraph graph;
  graph.addPass(RenderPassId::DepthToReadOnly, {}, noopRecord());

  const RenderPassNode *pass = graph.findPass(RenderPassId::DepthToReadOnly);
  ASSERT_NE(pass, nullptr);
  ASSERT_EQ(pass->transitions.size(), 1u);
  EXPECT_EQ(pass->transitions.front().resource, RenderResourceId::SceneDepth);
  EXPECT_EQ(pass->transitions.front().before,
            container::renderer::RenderResourceState::DepthStencilAttachment);
  EXPECT_EQ(pass->transitions.front().after,
            container::renderer::RenderResourceState::DepthStencilReadOnly);
}

TEST(RenderGraphTests, SetPassResourceTransitionsRejectsInvalidResource) {
  RenderGraph graph;
  graph.addPass(RenderPassId::Bloom, {}, noopRecord());

  EXPECT_THROW(graph.setPassResourceTransitions(
                   RenderPassId::Bloom,
                   {{RenderResourceId::Invalid,
                     container::renderer::RenderResourceState::ColorAttachment,
                     container::renderer::RenderResourceState::ShaderRead}}),
               std::runtime_error);

  ASSERT_TRUE(graph.setPassResourceTransitions(
      RenderPassId::Bloom,
      {{RenderResourceId::SceneColor,
        container::renderer::RenderResourceState::ColorAttachment,
        container::renderer::RenderResourceState::ShaderRead}}));

  const RenderPassNode *pass = graph.findPass(RenderPassId::Bloom);
  ASSERT_NE(pass, nullptr);
  ASSERT_EQ(pass->transitions.size(), 1u);
  EXPECT_EQ(pass->transitions.front().resource, RenderResourceId::SceneColor);
}

TEST(RenderGraphTests, ActivePredicateFollowsExecutionStatus) {
  RenderGraph graph;
  graph.addPass(RenderPassId::Bloom, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Bloom, {}, {},
                                          {RenderResourceId::BloomTexture}));

  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {RenderResourceId::BloomTexture}, {}, {}));

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::Bloom, false));

  const auto *status = graph.executionStatus(RenderPassId::FrustumCull);
  ASSERT_NE(status, nullptr);
  EXPECT_FALSE(status->active);
  EXPECT_FALSE(graph.isPassActive(RenderPassId::FrustumCull));

  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::Bloom, true));

  status = graph.executionStatus(RenderPassId::FrustumCull);
  ASSERT_NE(status, nullptr);
  EXPECT_TRUE(status->active);
  EXPECT_TRUE(graph.isPassActive(RenderPassId::FrustumCull));
  EXPECT_FALSE(graph.setPassEnabled(RenderPassId::PostProcess, false));
  EXPECT_EQ(graph.executionStatus(RenderPassId::PostProcess), nullptr);
}

TEST(RenderGraphTests, SetPassRecordUpdatesActivePlan) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, {});

  const auto *status = graph.executionStatus(RenderPassId::FrustumCull);
  ASSERT_NE(status, nullptr);
  EXPECT_FALSE(status->active);
  EXPECT_EQ(status->skipReason, RenderPassSkipReason::MissingRecordCallback);

  ASSERT_TRUE(graph.setPassRecord(RenderPassId::FrustumCull, noopRecord()));

  status = graph.executionStatus(RenderPassId::FrustumCull);
  ASSERT_NE(status, nullptr);
  EXPECT_TRUE(status->active);
  EXPECT_TRUE(graph.isPassActive(RenderPassId::FrustumCull));
}

TEST(RenderGraphTests, ExecuteSkipsPassWhenReadinessFailsAtRuntime) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;
  std::vector<RenderPassId> began;

  graph.addPass(RenderPassId::FrustumCull, {},
                recordPass(recorded, RenderPassId::FrustumCull));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::FrustumCull,
      [](const FrameRecordParams &) { return notNeeded(); }));

  RenderPassExecutionHooks hooks{};
  hooks.beginPass = [&](RenderPassId id, VkCommandBuffer) {
    began.push_back(id);
  };
  FrameRecordParams params{};
  graph.execute(VK_NULL_HANDLE, params, hooks);

  EXPECT_TRUE(recorded.empty());
  EXPECT_TRUE(began.empty());

  const auto *status =
      statusFor(graph.lastFrameExecutionStatuses(), RenderPassId::FrustumCull);
  ASSERT_NE(status, nullptr);
  EXPECT_FALSE(status->active);
  EXPECT_EQ(status->skipReason, RenderPassSkipReason::NotNeeded);
  EXPECT_TRUE(graph.isPassActive(RenderPassId::FrustumCull));
}

TEST(RenderGraphTests, PrepareFramePublishesRuntimeStatusBeforeExecute) {
  RenderGraph graph;

  graph.addPass(RenderPassId::TileCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::TileCull, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::TileCull,
      [](const FrameRecordParams &) { return notNeeded(); }));

  FrameRecordParams params{};
  graph.prepareFrame(params);

  const auto *status =
      statusFor(graph.lastFrameExecutionStatuses(), RenderPassId::TileCull);
  ASSERT_NE(status, nullptr);
  EXPECT_FALSE(status->active);
  EXPECT_EQ(status->skipReason, RenderPassSkipReason::NotNeeded);

  // The static plan remains available for UI/topology queries; prepared-frame
  // status is exposed through lastFrameExecutionStatuses().
  EXPECT_TRUE(graph.isPassActive(RenderPassId::TileCull));
}

TEST(RenderGraphTests, PrepareFrameIsIdempotentForSameFrameSignature) {
  RenderGraph graph;
  int readinessCalls = 0;

  graph.addPass(RenderPassId::TileCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::TileCull, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::TileCull,
                                     [&](const FrameRecordParams &) {
                                       ++readinessCalls;
                                       return RenderPassReadiness{};
                                     }));

  FrameRecordParams params{};
  params.runtime.frameSlot = 7u;
  params.runtime.imageIndex = 2u;
  graph.prepareFrame(params);
  graph.prepareFrame(params);

  EXPECT_EQ(readinessCalls, 1);

  params.runtime.imageIndex = 1u;
  graph.prepareFrame(params);

  EXPECT_EQ(readinessCalls, 2);
}

TEST(RenderGraphTests, PrepareFrameRefreshesInPlaceGeometryDrawRanges) {
  RenderGraph graph;
  std::vector<container::renderer::DrawCommand> scene{{.indexCount = 96u}};
  std::vector<container::renderer::DrawCommand> bim{{.indexCount = 72u}};
  std::vector<uint32_t> observedIndexCounts;
  graph.addPass(RenderPassId::DepthPrepass, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::DepthPrepass, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::DepthPrepass, [&](const FrameRecordParams& params) {
        observedIndexCounts.push_back(params.draws.opaqueDrawCommands->front().indexCount);
        observedIndexCounts.push_back(params.bim.draws.opaqueDrawCommands->front().indexCount);
        return RenderPassReadiness{};
      }));
  FrameRecordParams params{};
  params.draws.opaqueDrawCommands = &scene;
  params.bim.draws.opaqueDrawCommands = &bim;

  graph.prepareFrame(params);
  scene.front().indexCount = 48u;
  ++params.draws.sourceRevision;
  graph.prepareFrame(params);
  bim.front().indexCount = 36u;
  ++params.bim.draws.sourceRevision;
  graph.prepareFrame(params);
  graph.prepareFrame(params);

  EXPECT_EQ(observedIndexCounts, (std::vector<uint32_t>{96u, 72u, 48u, 72u, 48u, 36u}));
}

TEST(RenderGraphTests, PrepareFrameRebuildsWhenAuxiliaryPbrServiceIsPublishedOrReplaced) {
  RenderGraph graph;
  int readinessCalls = 0;
  const container::renderer::PbrAuxiliaryPass* observed = nullptr;
  // These addresses are opaque identity tokens only. No Vulkan object is
  // constructed, accessed, or dereferenced by either callback or signature.
  alignas(void*) std::array<std::byte, sizeof(void*)> publishedToken{};
  alignas(void*) std::array<std::byte, sizeof(void*)> replacementToken{};
  auto* published = reinterpret_cast<container::renderer::PbrAuxiliaryPass*>(publishedToken.data());
  auto* replacement = reinterpret_cast<container::renderer::PbrAuxiliaryPass*>(replacementToken.data());
  ASSERT_NE(published, replacement);
  graph.addPass(RenderPassId::PbrAuxiliary, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::PbrAuxiliary, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::PbrAuxiliary, [&](const FrameRecordParams& params) {
        ++readinessCalls;
        observed = params.services.pbrAuxiliaryPass;
        return observed ? RenderPassReadiness{} : notNeeded();
      }));
  FrameRecordParams params{};
  params.runtime.frameSlot = 7u;
  params.runtime.imageIndex = 2u;
  auto expectState = [&](bool active, int calls) {
    graph.prepareFrame(params);
    graph.prepareFrame(params);
    EXPECT_EQ(readinessCalls, calls);
    EXPECT_EQ(observed, params.services.pbrAuxiliaryPass);
    const auto* status = statusFor(graph.lastFrameExecutionStatuses(), RenderPassId::PbrAuxiliary);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->active, active);
    EXPECT_EQ(status->skipReason, active ? RenderPassSkipReason::None : RenderPassSkipReason::NotNeeded);
  };
  expectState(false, 1);
  params.services.pbrAuxiliaryPass = published;
  expectState(true, 2);
  params.services.pbrAuxiliaryPass = replacement;
  expectState(true, 3);
  params.services.pbrAuxiliaryPass = nullptr;
  expectState(false, 4);
}

TEST(RenderGraphTests, PrepareFrameRebuildsWhenExposureModeChanges) {
  RenderGraph graph;
  int readinessCalls = 0;

  graph.addPass(RenderPassId::ExposureAdaptation, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::ExposureAdaptation, {},
                                          {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::ExposureAdaptation, [&](const FrameRecordParams &params) {
        ++readinessCalls;
        return params.postProcess.exposureSettings.mode ==
                       container::gpu::kExposureModeAuto
                   ? RenderPassReadiness{}
                   : notNeeded();
      }));

  FrameRecordParams params{};
  params.postProcess.exposureSettings.mode =
      container::gpu::kExposureModeManual;
  graph.prepareFrame(params);

  params.postProcess.exposureSettings.mode = container::gpu::kExposureModeAuto;
  graph.prepareFrame(params);

  EXPECT_EQ(readinessCalls, 2);
  const auto *exposureStatus = statusFor(graph.lastFrameExecutionStatuses(),
                                         RenderPassId::ExposureAdaptation);
  ASSERT_NE(exposureStatus, nullptr);
  EXPECT_TRUE(exposureStatus->active);
}

TEST(RenderGraphTests, ExecutePreparedFrameConsumesPreparedPlan) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;
  int readinessCalls = 0;
  bool ready = false;

  graph.addPass(RenderPassId::TileCull, {},
                recordPass(recorded, RenderPassId::TileCull));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::TileCull, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::TileCull, [&](const FrameRecordParams &) {
        ++readinessCalls;
        return ready ? RenderPassReadiness{} : notNeeded();
      }));

  FrameRecordParams params{};
  graph.prepareFrame(params);
  ready = true;
  graph.executePreparedFrame(VK_NULL_HANDLE, params);

  EXPECT_TRUE(recorded.empty());
  EXPECT_EQ(readinessCalls, 1);
}

TEST(RenderGraphTests, ExecutePreparedFrameRebuildsAfterReadinessMutation) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;
  int readinessCalls = 0;

  graph.addPass(RenderPassId::TileCull, {},
                recordPass(recorded, RenderPassId::TileCull));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::TileCull, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::TileCull,
                                     [&](const FrameRecordParams &) {
                                       ++readinessCalls;
                                       return notNeeded();
                                     }));

  FrameRecordParams params{};
  graph.prepareFrame(params);
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::TileCull,
                                     [&](const FrameRecordParams &) {
                                       ++readinessCalls;
                                       return RenderPassReadiness{};
                                     }));

  graph.executePreparedFrame(VK_NULL_HANDLE, params);

  const std::vector<RenderPassId> expected = {RenderPassId::TileCull};
  EXPECT_EQ(recorded, expected);
  EXPECT_EQ(readinessCalls, 2);
}

TEST(RenderGraphTests, RuntimeSkippedWriterSkipsRequiredResourceReader) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;

  graph.addPass(RenderPassId::Bloom, {},
                recordPass(recorded, RenderPassId::Bloom));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Bloom, {}, {},
                                          {RenderResourceId::BloomTexture}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::Bloom,
      [](const FrameRecordParams &) { return notNeeded(); }));

  graph.addPass(RenderPassId::FrustumCull, {},
                recordPass(recorded, RenderPassId::FrustumCull));
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {RenderResourceId::BloomTexture}, {}, {}));

  FrameRecordParams params{};
  graph.execute(VK_NULL_HANDLE, params);

  EXPECT_TRUE(recorded.empty());

  const auto *readerStatus =
      statusFor(graph.lastFrameExecutionStatuses(), RenderPassId::FrustumCull);
  ASSERT_NE(readerStatus, nullptr);
  EXPECT_FALSE(readerStatus->active);
  EXPECT_EQ(readerStatus->skipReason, RenderPassSkipReason::MissingResource);
  EXPECT_EQ(readerStatus->blockingResource, RenderResourceId::BloomTexture);
}

TEST(RenderGraphTests, IsPassActiveUsesRuntimeStateInsideCallbacks) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;

  graph.addPass(RenderPassId::TileCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::TileCull, {}, {}, {}));
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::TileCull,
      [](const FrameRecordParams &) { return notNeeded(); }));

  graph.addPass(RenderPassId::Lighting, {RenderPassId::TileCull},
                [&](VkCommandBuffer, const FrameRecordParams &) {
                  EXPECT_FALSE(graph.isPassActive(RenderPassId::TileCull));
                  recorded.push_back(RenderPassId::Lighting);
                });
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Lighting, {}, {}, {}));

  FrameRecordParams params{};
  graph.execute(VK_NULL_HANDLE, params);

  const std::vector<RenderPassId> expected = {RenderPassId::Lighting};
  EXPECT_EQ(recorded, expected);
  EXPECT_TRUE(graph.isPassActive(RenderPassId::TileCull));
}

TEST(RenderGraphTests, ExecuteAllowsActiveQueriesInsidePassCallbacks) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;

  graph.addPass(RenderPassId::FrustumCull, {},
                [&](VkCommandBuffer, const FrameRecordParams &) {
                  EXPECT_TRUE(graph.isPassActive(RenderPassId::DepthPrepass));
                  recorded.push_back(RenderPassId::FrustumCull);
                });
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                recordPass(recorded, RenderPassId::DepthPrepass));

  FrameRecordParams params{};
  graph.execute(VK_NULL_HANDLE, params);

  const std::vector<RenderPassId> expected = {
      RenderPassId::FrustumCull,
      RenderPassId::DepthPrepass,
  };
  EXPECT_EQ(recorded, expected);
}

TEST(RenderGraphTests, CompileThrowsWhenRequiredInternalReadHasNoWriter) {
  RenderGraph graph;
  graph.addPass(RenderPassId::HiZGenerate, {}, noopRecord());

  EXPECT_THROW(graph.compile(), std::runtime_error);
}

TEST(RenderGraphTests, OptionalInternalReadDoesNotRequireWriter) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {}, {RenderResourceId::BloomTexture}, {}));

  EXPECT_NO_THROW(graph.compile());
}

TEST(RenderGraphTests, ResourceEdgeCanScheduleWriterBeforeReader) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {RenderResourceId::BloomTexture}, {}, {}));

  graph.addPass(RenderPassId::Bloom, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Bloom, {}, {},
                                          {RenderResourceId::BloomTexture}));

  graph.compile();

  EXPECT_LT(executionPosition(graph, RenderPassId::Bloom),
            executionPosition(graph, RenderPassId::FrustumCull));
}

TEST(RenderGraphTests,
     RayVisibilityProducerOrdersBeforeLightingAndRemainsOptional) {
  const auto optional = container::renderer::renderPassOptionalResourceReads(
      RenderPassId::Lighting);
  EXPECT_NE(std::find(optional.begin(), optional.end(),
                      RenderResourceId::RayShadowVisibility),
            optional.end());
  RenderGraph graph;
  graph.addPass(RenderPassId::Lighting, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::Lighting, {}, {RenderResourceId::RayShadowVisibility}, {}));
  EXPECT_NO_THROW(
      graph.compile()); // Raster-only graphs do not need a producer.
  graph.addPass(RenderPassId::RayShadowFilter, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::RayShadowFilter, {RenderResourceId::RayShadowRaw}, {},
      {RenderResourceId::RayShadowVisibility}));
  graph.addPass(RenderPassId::RayShadowTrace, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::RayShadowTrace,
                                          {RenderResourceId::RayScene}, {},
                                          {RenderResourceId::RayShadowRaw}));
  graph.addPass(RenderPassId::RaySceneBuild, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::RaySceneBuild, {}, {},
                                          {RenderResourceId::RayScene}));
  graph.compile();
  EXPECT_LT(executionPosition(graph, RenderPassId::RaySceneBuild),
            executionPosition(graph, RenderPassId::RayShadowTrace));
  EXPECT_LT(executionPosition(graph, RenderPassId::RayShadowTrace),
            executionPosition(graph, RenderPassId::RayShadowFilter));
  EXPECT_LT(executionPosition(graph, RenderPassId::RayShadowFilter),
            executionPosition(graph, RenderPassId::Lighting));
}

TEST(RenderGraphTests, DdgiResourceChainOrdersEveryRegistrationPermutation) {
  // Do not add explicit schedule dependencies: these edges must also order the
  // producer's command-buffer barriers when passes are registered differently.
  std::array registrationOrder{
      RenderPassId::Lighting, RenderPassId::RaySceneBuild,
      RenderPassId::DdgiTrace, RenderPassId::DdgiUpdate};
  const std::vector expectedOrder{
      RenderPassId::RaySceneBuild, RenderPassId::DdgiTrace,
      RenderPassId::DdgiUpdate, RenderPassId::Lighting};
  const std::array expectedEdges{
      container::renderer::RenderResourceEdge{RenderResourceId::RayScene,
                                              RenderPassId::RaySceneBuild,
                                              RenderPassId::DdgiTrace},
      container::renderer::RenderResourceEdge{RenderResourceId::DdgiRays,
                                              RenderPassId::DdgiTrace,
                                              RenderPassId::DdgiUpdate},
      container::renderer::RenderResourceEdge{RenderResourceId::DdgiIrradiance,
                                              RenderPassId::DdgiUpdate,
                                              RenderPassId::Lighting}};
  uint32_t permutationCount = 0;
  do {
    SCOPED_TRACE(permutationCount);
    RenderGraph graph;
    for (const auto id : registrationOrder) {
      graph.addPass(id, {}, noopRecord());
      ASSERT_TRUE(setDdgiResourceAccess(graph, id));
    }
    graph.compile();
    const auto order = graph.executionPassIds();
    EXPECT_EQ(std::vector(order.begin(), order.end()), expectedOrder);
    const auto edges = graph.resourceEdges();
    ASSERT_EQ(edges.size(), expectedEdges.size());
    for (const auto &expected : expectedEdges) {
      EXPECT_NE(std::ranges::find_if(edges,
                                     [&](const auto &edge) {
                                       return edge.resource ==
                                                  expected.resource &&
                                              edge.writer == expected.writer &&
                                              edge.reader == expected.reader;
                                     }),
                edges.end());
    }
    EXPECT_EQ(execute(graph), expectedOrder);
    ++permutationCount;
  } while (std::next_permutation(registrationOrder.begin(),
                                 registrationOrder.end()));
  EXPECT_EQ(permutationCount, 24u);
}

TEST(RenderGraphTests, DdgiProducerPassesAreProtectedAndEnabledByDefault) {
  RenderGraph graph;
  for (const auto id : {RenderPassId::RaySceneBuild, RenderPassId::DdgiTrace,
                        RenderPassId::DdgiUpdate, RenderPassId::Lighting}) {
    EXPECT_TRUE(container::renderer::isProtectedRenderPass(id));
    graph.addPass(id, {}, noopRecord());
    ASSERT_TRUE(setDdgiResourceAccess(graph, id));
    ASSERT_NE(graph.findPass(id), nullptr);
    EXPECT_TRUE(graph.findPass(id)->enabled);
  }
  const auto recorded = execute(graph);
  ASSERT_EQ(recorded.size(), 4u);
  EXPECT_EQ(recorded.back(), RenderPassId::Lighting);
  EXPECT_TRUE(activeContains(graph, RenderPassId::DdgiTrace));
  EXPECT_TRUE(activeContains(graph, RenderPassId::DdgiUpdate));
}

TEST(RenderGraphTests, LightingDoesNotRequireDdgiProducers) {
  EXPECT_TRUE(
      resourceSpanContains(container::renderer::renderPassOptionalResourceReads(
                               RenderPassId::Lighting),
                           RenderResourceId::DdgiIrradiance));
  EXPECT_FALSE(resourceSpanContains(
      container::renderer::renderPassResourceReads(RenderPassId::Lighting),
      RenderResourceId::DdgiIrradiance));
  RenderGraph graph;
  graph.addPass(RenderPassId::Lighting, {}, noopRecord());
  ASSERT_TRUE(setDdgiResourceAccess(graph, RenderPassId::Lighting));
  EXPECT_NO_THROW(graph.compile());
  EXPECT_TRUE(graph.resourceEdges().empty());
  EXPECT_EQ(execute(graph), std::vector{RenderPassId::Lighting});
}

TEST(RenderGraphTests, SkippedDdgiUpdateKeepsLightingFallbackLookupAvailable) {
  RenderGraph graph;
  std::vector<RenderPassId> recorded;
  // A disabled/unsupported DDGI manager provides this initialized fallback
  // descriptor before graph execution, independently of this frame's updates.
  const auto fallbackSet = reinterpret_cast<VkDescriptorSet>(uintptr_t{0xDD61});
  FrameRecordParams params{};
  params.services.ddgiReadDescriptorSet = fallbackSet;
  graph.addPass(RenderPassId::Lighting, {},
                [&](VkCommandBuffer, const FrameRecordParams &frame) {
                  EXPECT_EQ(frame.services.ddgiReadDescriptorSet, fallbackSet);
                  recorded.push_back(RenderPassId::Lighting);
                });
  ASSERT_TRUE(setDdgiResourceAccess(graph, RenderPassId::Lighting));
  for (const auto id : {RenderPassId::DdgiUpdate, RenderPassId::DdgiTrace,
                        RenderPassId::RaySceneBuild}) {
    graph.addPass(id, {}, recordPass(recorded, id));
    ASSERT_TRUE(setDdgiResourceAccess(graph, id));
  }
  ASSERT_TRUE(graph.setPassReadiness(
      RenderPassId::DdgiTrace,
      [](const FrameRecordParams &) { return notNeeded(); }));
  graph.execute(VK_NULL_HANDLE, params);
  EXPECT_EQ(recorded,
            (std::vector{RenderPassId::RaySceneBuild, RenderPassId::Lighting}));
  const auto statuses = graph.lastFrameExecutionStatuses();
  const auto *traceStatus = statusFor(statuses, RenderPassId::DdgiTrace);
  ASSERT_NE(traceStatus, nullptr);
  EXPECT_EQ(traceStatus->skipReason, RenderPassSkipReason::NotNeeded);
  const auto *updateStatus = statusFor(statuses, RenderPassId::DdgiUpdate);
  ASSERT_NE(updateStatus, nullptr);
  EXPECT_EQ(updateStatus->skipReason, RenderPassSkipReason::MissingResource);
  EXPECT_EQ(updateStatus->blockingResource, RenderResourceId::DdgiRays);
  const auto *lightingStatus = statusFor(statuses, RenderPassId::Lighting);
  ASSERT_NE(lightingStatus, nullptr);
  EXPECT_TRUE(lightingStatus->active);
  EXPECT_EQ(lightingStatus->skipReason, RenderPassSkipReason::None);
}

TEST(RenderGraphTests, ResourceAccessMutationInvalidatesCompiledSchedule) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(
      graph.setPassResourceAccess(RenderPassId::FrustumCull, {}, {}, {}));

  graph.addPass(RenderPassId::Bloom, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Bloom, {}, {},
                                          {RenderResourceId::BloomTexture}));

  graph.compile();
  EXPECT_LT(executionPosition(graph, RenderPassId::FrustumCull),
            executionPosition(graph, RenderPassId::Bloom));

  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::FrustumCull, {RenderResourceId::BloomTexture}, {}, {}));

  EXPECT_LT(executionPosition(graph, RenderPassId::Bloom),
            executionPosition(graph, RenderPassId::FrustumCull));
}

TEST(RenderGraphTests, ScheduleDependencyMutationInvalidatesCompiledSchedule) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(
      graph.setPassResourceAccess(RenderPassId::FrustumCull, {}, {}, {}));

  graph.addPass(RenderPassId::DepthPrepass, {}, noopRecord());
  ASSERT_TRUE(
      graph.setPassResourceAccess(RenderPassId::DepthPrepass, {}, {}, {}));

  graph.compile();
  EXPECT_LT(executionPosition(graph, RenderPassId::FrustumCull),
            executionPosition(graph, RenderPassId::DepthPrepass));

  ASSERT_TRUE(graph.setPassScheduleDependencies(RenderPassId::FrustumCull,
                                                {RenderPassId::DepthPrepass}));

  EXPECT_LT(executionPosition(graph, RenderPassId::DepthPrepass),
            executionPosition(graph, RenderPassId::FrustumCull));
}

TEST(RenderGraphTests, ScheduleDependencyMutationRejectsInvalidDependency) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  graph.addPass(RenderPassId::DepthPrepass, {RenderPassId::FrustumCull},
                noopRecord());

  EXPECT_THROW(graph.setPassScheduleDependencies(RenderPassId::DepthPrepass,
                                                 {RenderPassId::Invalid}),
               std::runtime_error);
  EXPECT_THROW(graph.setPassScheduleDependencies(
                   RenderPassId::DepthPrepass,
                   {RenderPassId::FrustumCull, RenderPassId::FrustumCull}),
               std::runtime_error);

  const auto *pass = graph.findPass(RenderPassId::DepthPrepass);
  ASSERT_NE(pass, nullptr);
  ASSERT_EQ(pass->scheduleDependencies.size(), 1u);
  EXPECT_EQ(pass->scheduleDependencies.front(), RenderPassId::FrustumCull);
}

TEST(RenderGraphTests, CompileThrowsForResourceDependencyCycle) {
  RenderGraph graph;
  graph.addPass(RenderPassId::FrustumCull, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::FrustumCull,
                                          {RenderResourceId::BloomTexture}, {},
                                          {RenderResourceId::SceneColor}));

  graph.addPass(RenderPassId::Bloom, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::Bloom,
                                          {RenderResourceId::SceneColor}, {},
                                          {RenderResourceId::BloomTexture}));

  EXPECT_THROW(graph.compile(), std::runtime_error);
}

TEST(RenderGraphTests, DefaultScheduleModelsCurrentFrameFlow) {
  constexpr std::array passes = {
      RenderPassId::FrustumCull,
      RenderPassId::DepthPrepass,
      RenderPassId::HiZGenerate,
      RenderPassId::OcclusionCull,
      RenderPassId::CullStatsReadback,
      RenderPassId::GBuffer,
      RenderPassId::TransparentPick,
      RenderPassId::OitClear,
      RenderPassId::ShadowCullCascade0,
      RenderPassId::ShadowCullCascade1,
      RenderPassId::ShadowCullCascade2,
      RenderPassId::ShadowCullCascade3,
      RenderPassId::ShadowCascade0,
      RenderPassId::ShadowCascade1,
      RenderPassId::ShadowCascade2,
      RenderPassId::ShadowCascade3,
      RenderPassId::LocalShadowDepth,
      RenderPassId::DepthToReadOnly,
      RenderPassId::TileCull,
      RenderPassId::GTAO,
      RenderPassId::Lighting,
      RenderPassId::TemporalVelocity,
      RenderPassId::TemporalResolve,
      RenderPassId::TransformGizmos,
      RenderPassId::OitResolve,
      RenderPassId::ExposureAdaptation,
      RenderPassId::Bloom,
      RenderPassId::PostProcess,
  };

  RenderGraph graph;
  for (auto it = passes.rbegin(); it != passes.rend(); ++it) {
    graph.addPass(*it, noopRecord());
  }

  graph.compile();

  EXPECT_LT(executionPosition(graph, RenderPassId::FrustumCull),
            executionPosition(graph, RenderPassId::DepthPrepass));
  EXPECT_LT(executionPosition(graph, RenderPassId::DepthPrepass),
            executionPosition(graph, RenderPassId::HiZGenerate));
  EXPECT_LT(executionPosition(graph, RenderPassId::HiZGenerate),
            executionPosition(graph, RenderPassId::OcclusionCull));
  EXPECT_LT(executionPosition(graph, RenderPassId::OcclusionCull),
            executionPosition(graph, RenderPassId::GBuffer));
  EXPECT_LT(executionPosition(graph, RenderPassId::GBuffer),
            executionPosition(graph, RenderPassId::TransparentPick));
  EXPECT_LT(executionPosition(graph, RenderPassId::TransparentPick),
            executionPosition(graph, RenderPassId::DepthToReadOnly));
  EXPECT_LT(executionPosition(graph, RenderPassId::LocalShadowDepth),
            executionPosition(graph, RenderPassId::DepthToReadOnly));
  EXPECT_LT(executionPosition(graph, RenderPassId::DepthToReadOnly),
            executionPosition(graph, RenderPassId::Lighting));
  EXPECT_LT(executionPosition(graph, RenderPassId::Lighting),
            executionPosition(graph, RenderPassId::TemporalVelocity));
  EXPECT_LT(executionPosition(graph, RenderPassId::TemporalVelocity),
            executionPosition(graph, RenderPassId::TemporalResolve));
  EXPECT_LT(executionPosition(graph, RenderPassId::TemporalResolve),
            executionPosition(graph, RenderPassId::TransformGizmos));
  EXPECT_LT(executionPosition(graph, RenderPassId::TransformGizmos),
            executionPosition(graph, RenderPassId::OitResolve));
  EXPECT_LT(executionPosition(graph, RenderPassId::OitResolve),
            executionPosition(graph, RenderPassId::ExposureAdaptation));
  EXPECT_LT(executionPosition(graph, RenderPassId::ExposureAdaptation),
            executionPosition(graph, RenderPassId::Bloom));
  EXPECT_LT(executionPosition(graph, RenderPassId::Bloom),
            executionPosition(graph, RenderPassId::PostProcess));
  EXPECT_TRUE(resourceSpanContains(container::renderer::renderPassResourceReads(
                                       RenderPassId::LocalShadowDepth),
                                   RenderResourceId::LocalShadowData));
  EXPECT_TRUE(
      resourceSpanContains(container::renderer::renderPassResourceWrites(
                               RenderPassId::LocalShadowDepth),
                           RenderResourceId::LocalShadowAtlas));
  EXPECT_TRUE(
      resourceSpanContains(container::renderer::renderPassOptionalResourceReads(
                               RenderPassId::Lighting),
                           RenderResourceId::LocalShadowAtlas));
  EXPECT_FALSE(
      passSpanContains(container::renderer::renderPassScheduleDependencies(
                           RenderPassId::LocalShadowDepth),
                       RenderPassId::ShadowCascade0));
  EXPECT_FALSE(
      passSpanContains(container::renderer::renderPassScheduleDependencies(
                           RenderPassId::LocalShadowDepth),
                       RenderPassId::ShadowCascade3));
  EXPECT_FALSE(
      passSpanContains(container::renderer::renderPassScheduleDependencies(
                           RenderPassId::DepthToReadOnly),
                       RenderPassId::LocalShadowDepth));
}

TEST(RenderGraphTests, ReflectionIdsCaptureBothOpaqueWritersBeforeTransparentPicking) {
  using Pass = RenderPassId;
  using Resource = RenderResourceId;
  RenderGraph graph;
  graph.addPass(Pass::TransparentPick, {Pass::GBuffer}, noopRecord());
  graph.addPass(Pass::ReflectionSurfaceIds, {Pass::GBuffer}, noopRecord());
  graph.addPass(Pass::ScreenReflections, {Pass::TransparentPick}, noopRecord());
  graph.addPass(Pass::BimGBuffer, {Pass::GBuffer}, noopRecord());
  graph.addPass(Pass::GBuffer, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(Pass::GBuffer, {}, {}, {Resource::PickId}));
  ASSERT_TRUE(graph.setPassResourceAccess(Pass::BimGBuffer, {Resource::PickId}, {}, {Resource::PickId}));
  ASSERT_TRUE(graph.setPassResourceAccess(Pass::ReflectionSurfaceIds, {Resource::PickId}, {},
                                          {Resource::ReflectionSurfaceIds}));
  ASSERT_TRUE(graph.setPassResourceAccess(Pass::TransparentPick, {}, {}, {Resource::PickId}));
  ASSERT_TRUE(graph.setPassResourceAccess(Pass::ScreenReflections, {}, {Resource::ReflectionSurfaceIds}, {}));

  EXPECT_EQ(execute(graph), (std::vector{Pass::GBuffer, Pass::BimGBuffer, Pass::ReflectionSurfaceIds,
                                        Pass::TransparentPick, Pass::ScreenReflections}));
  ASSERT_TRUE(graph.setPassReadiness(Pass::ReflectionSurfaceIds, [](const FrameRecordParams&) { return notNeeded(); }));
  EXPECT_EQ(execute(graph), (std::vector{Pass::GBuffer, Pass::BimGBuffer,
                                        Pass::TransparentPick, Pass::ScreenReflections}));
}

TEST(RenderGraphTests, PresentationOverlaysAndOpenVdbFollowScreenReflections) {
  RenderGraph graph;
  graph.addPass(RenderPassId::OitResolve, {RenderPassId::VolumetricFog},
                noopRecord());
  graph.addPass(RenderPassId::VolumetricFog, {RenderPassId::OpenVdbVolume},
                noopRecord());
  graph.addPass(RenderPassId::OpenVdbVolume, noopRecord());
  graph.addPass(RenderPassId::VolumetricFogPrepare, {RenderPassId::Lighting}, noopRecord());
  graph.addPass(RenderPassId::BimReflectionDisplayOverlays,
                {RenderPassId::ScreenReflections, RenderPassId::SceneRefractionSnapshot}, noopRecord());
  graph.addPass(RenderPassId::SceneRefractionSnapshot,
                {RenderPassId::Lighting, RenderPassId::ScreenReflections}, noopRecord());
  graph.addPass(RenderPassId::ScreenReflections, {RenderPassId::Lighting},
                noopRecord());
  graph.addPass(RenderPassId::Lighting, {}, noopRecord());
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::Lighting, {}, {},
      {RenderResourceId::SceneColor, RenderResourceId::SceneDepth,
       RenderResourceId::OitStorage}));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::ScreenReflections,
                                          {RenderResourceId::SceneColor}, {},
                                          {RenderResourceId::SceneColor}));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::SceneRefractionSnapshot,
                                          {RenderResourceId::SceneColor}, {}, {}));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::BimReflectionDisplayOverlays,
                                          {RenderResourceId::SceneColor}, {},
                                          {RenderResourceId::SceneColor}));
  ASSERT_TRUE(graph.setPassResourceAccess(
      RenderPassId::VolumetricFog, {RenderResourceId::SceneColor},
      {RenderResourceId::OitStorage}, {RenderResourceId::SceneColor}));
  ASSERT_TRUE(graph.setPassResourceAccess(RenderPassId::VolumetricFogPrepare, {}, {},
                                          {RenderResourceId::VolumetricFogFroxels}));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::VolumetricFogPrepare,
                                     [](const FrameRecordParams&) { return notNeeded(); }));
  const auto hasSnapshot = [](const FrameRecordParams& params) {
    return params.runtime.sceneRefraction.colorSnapshot != VK_NULL_HANDLE;
  };
  bool reflections = true;
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::SceneRefractionSnapshot, [hasSnapshot](const FrameRecordParams& params) {
    return hasSnapshot(params) ? RenderPassReadiness{} : notNeeded();
  }));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::BimReflectionDisplayOverlays, [&](const FrameRecordParams& params) {
    return reflections || hasSnapshot(params) ? RenderPassReadiness{} : notNeeded();
  }));

  EXPECT_EQ(execute(graph), (std::vector{RenderPassId::Lighting,
                                        RenderPassId::ScreenReflections,
                                        RenderPassId::BimReflectionDisplayOverlays,
                                        RenderPassId::OpenVdbVolume,
                                        RenderPassId::VolumetricFog,
                                        RenderPassId::OitResolve}));

  reflections = false;
  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::ScreenReflections, false));
  EXPECT_EQ(execute(graph), (std::vector{RenderPassId::Lighting,
                                        RenderPassId::OpenVdbVolume,
                                        RenderPassId::VolumetricFog,
                                        RenderPassId::OitResolve}));
  FrameRecordParams refraction{};
  refraction.runtime.sceneRefraction.colorSnapshot = reinterpret_cast<VkImage>(1u);
  EXPECT_FALSE(passSpanContains(graph.lastFrameActiveExecutionPassIds(), RenderPassId::SceneRefractionSnapshot));
  graph.prepareFrame(refraction);
  EXPECT_TRUE(passSpanContains(graph.lastFrameActiveExecutionPassIds(), RenderPassId::SceneRefractionSnapshot));
  EXPECT_TRUE(passSpanContains(graph.lastFrameActiveExecutionPassIds(), RenderPassId::BimReflectionDisplayOverlays));
  EXPECT_EQ(execute(graph, refraction), (std::vector{RenderPassId::Lighting,
                                                    RenderPassId::SceneRefractionSnapshot,
                                                    RenderPassId::BimReflectionDisplayOverlays,
                                                    RenderPassId::OpenVdbVolume,
                                                    RenderPassId::VolumetricFog,
                                                    RenderPassId::OitResolve}));

  reflections = true;
  ASSERT_TRUE(graph.setPassEnabled(RenderPassId::ScreenReflections, true));
  EXPECT_EQ(execute(graph, refraction), (std::vector{RenderPassId::Lighting,
                                                    RenderPassId::ScreenReflections,
                                                    RenderPassId::SceneRefractionSnapshot,
                                                    RenderPassId::BimReflectionDisplayOverlays,
                                                    RenderPassId::OpenVdbVolume,
                                                    RenderPassId::VolumetricFog,
                                                    RenderPassId::OitResolve}));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::OpenVdbVolume,
                                     [](const FrameRecordParams &) {
                                       return notNeeded();
                                     }));
  EXPECT_EQ(execute(graph), (std::vector{RenderPassId::Lighting,
                                        RenderPassId::ScreenReflections,
                                        RenderPassId::BimReflectionDisplayOverlays,
                                        RenderPassId::VolumetricFog,
                                        RenderPassId::OitResolve}));

  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::VolumetricFogPrepare,
                                     [](const FrameRecordParams&) { return RenderPassReadiness{}; }));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::OpenVdbVolume,
                                     [](const FrameRecordParams&) { return RenderPassReadiness{}; }));
  ASSERT_TRUE(graph.setPassReadiness(RenderPassId::VolumetricFog,
                                     [](const FrameRecordParams&) { return notNeeded(); }));
  const auto combined = execute(graph);
  const auto position = [&combined](RenderPassId pass) {
    return std::ranges::find(combined, pass);
  };
  EXPECT_LT(position(RenderPassId::VolumetricFogPrepare), position(RenderPassId::OpenVdbVolume));
  EXPECT_LT(position(RenderPassId::ScreenReflections), position(RenderPassId::OpenVdbVolume));
  EXPECT_LT(position(RenderPassId::OpenVdbVolume), position(RenderPassId::OitResolve));
  EXPECT_EQ(position(RenderPassId::VolumetricFog), combined.end());
}

TEST(RenderGraphTests, CullStatsReadbackRunsWhenCullingIsDisabledOrSkipped) {
  for (const bool runtimeSkip : {false, true}) {
    SCOPED_TRACE(runtimeSkip);
    RenderGraph graph;
    for (const RenderPassId id :
         {RenderPassId::FrustumCull, RenderPassId::DepthPrepass,
          RenderPassId::HiZGenerate, RenderPassId::OcclusionCull,
          RenderPassId::CullStatsReadback}) {
      graph.addPass(id, noopRecord());
    }
    for (const RenderPassId id :
         {RenderPassId::FrustumCull, RenderPassId::OcclusionCull}) {
      if (runtimeSkip) {
        graph.setPassReadiness(
            id, [](const FrameRecordParams &) { return notNeeded(); });
      } else {
        ASSERT_TRUE(graph.setPassEnabled(id, false));
      }
    }

    const auto recorded = execute(graph);
    EXPECT_NE(std::ranges::find(recorded, RenderPassId::CullStatsReadback),
              recorded.end());
    EXPECT_TRUE(graph.isPassActive(RenderPassId::CullStatsReadback));
  }
}

TEST(RenderGraphTests, OpenWorldFrameDoesNotRequireLocalShadowDepthPass) {
  constexpr std::array passes = {
      RenderPassId::FrustumCull,        RenderPassId::DepthPrepass,
      RenderPassId::HiZGenerate,        RenderPassId::OcclusionCull,
      RenderPassId::CullStatsReadback,  RenderPassId::GBuffer,
      RenderPassId::TransparentPick,    RenderPassId::ShadowCullCascade0,
      RenderPassId::ShadowCullCascade1, RenderPassId::ShadowCullCascade2,
      RenderPassId::ShadowCullCascade3, RenderPassId::ShadowCascade0,
      RenderPassId::ShadowCascade1,     RenderPassId::ShadowCascade2,
      RenderPassId::ShadowCascade3,     RenderPassId::DepthToReadOnly,
  };

  RenderGraph graph;
  for (auto it = passes.rbegin(); it != passes.rend(); ++it) {
    graph.addPass(*it, noopRecord());
  }

  EXPECT_NO_THROW(graph.compile());
  EXPECT_LT(executionPosition(graph, RenderPassId::ShadowCascade3),
            executionPosition(graph, RenderPassId::DepthToReadOnly));
}

TEST(RenderGraphTests, BimPassesSlotIntoFrameOrderWhenRegistered) {
  constexpr std::array passes = {
      RenderPassId::FrustumCull,
      RenderPassId::DepthPrepass,
      RenderPassId::BimDepthPrepass,
      RenderPassId::HiZGenerate,
      RenderPassId::OcclusionCull,
      RenderPassId::CullStatsReadback,
      RenderPassId::GBuffer,
      RenderPassId::BimGBuffer,
      RenderPassId::TransparentPick,
      RenderPassId::OitClear,
      RenderPassId::ShadowCullCascade0,
      RenderPassId::ShadowCullCascade1,
      RenderPassId::ShadowCullCascade2,
      RenderPassId::ShadowCullCascade3,
      RenderPassId::ShadowCascade0,
      RenderPassId::ShadowCascade1,
      RenderPassId::ShadowCascade2,
      RenderPassId::ShadowCascade3,
      RenderPassId::LocalShadowDepth,
      RenderPassId::DepthToReadOnly,
      RenderPassId::TileCull,
      RenderPassId::GTAO,
      RenderPassId::Lighting,
      RenderPassId::TemporalVelocity,
      RenderPassId::TemporalResolve,
      RenderPassId::TransformGizmos,
  };

  RenderGraph graph;
  for (auto it = passes.rbegin(); it != passes.rend(); ++it) {
    graph.addPass(*it, noopRecord());
  }

  graph.compile();

  EXPECT_LT(executionPosition(graph, RenderPassId::DepthPrepass),
            executionPosition(graph, RenderPassId::BimDepthPrepass));
  EXPECT_LT(executionPosition(graph, RenderPassId::BimDepthPrepass),
            executionPosition(graph, RenderPassId::HiZGenerate));
  EXPECT_LT(executionPosition(graph, RenderPassId::HiZGenerate),
            executionPosition(graph, RenderPassId::OcclusionCull));
  EXPECT_LT(executionPosition(graph, RenderPassId::OcclusionCull),
            executionPosition(graph, RenderPassId::GBuffer));
  EXPECT_LT(executionPosition(graph, RenderPassId::BimDepthPrepass),
            executionPosition(graph, RenderPassId::GBuffer));
  EXPECT_LT(executionPosition(graph, RenderPassId::GBuffer),
            executionPosition(graph, RenderPassId::BimGBuffer));
  EXPECT_LT(executionPosition(graph, RenderPassId::BimGBuffer),
            executionPosition(graph, RenderPassId::TransparentPick));
  EXPECT_LT(executionPosition(graph, RenderPassId::TransparentPick),
            executionPosition(graph, RenderPassId::DepthToReadOnly));
  EXPECT_LT(executionPosition(graph, RenderPassId::DepthToReadOnly),
            executionPosition(graph, RenderPassId::Lighting));
  EXPECT_LT(executionPosition(graph, RenderPassId::Lighting),
            executionPosition(graph, RenderPassId::TransformGizmos));
}
