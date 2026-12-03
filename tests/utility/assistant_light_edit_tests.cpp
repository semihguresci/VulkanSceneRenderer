#include "Container/utility/AssistantLightEdit.h"

#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <string>

namespace {

namespace assistant = container::ui::assistant;
namespace renderer = container::renderer;
using Status = assistant::LightIntensityProposalStatus;

assistant::LightIntensityContext selectedLight() {
  assistant::LightIntensityContext context;
  context.target.ownerIdentity = 17;
  context.target.assetIdentity = 23;
  context.target.graphIdentity = 29;
  context.target.scene = 0;
  context.target.incarnation = 31;
  context.target.revision = 37;
  context.target.id = {renderer::EditableLightType::Point, renderer::EditableLightSource::Imported, 2};
  context.sceneRevision = {41, 47, 53, 59};
  context.selectionRevision = 43;
  context.intensity = 18.0f;
  context.lightLabel = "Imported Point 2";
  context.unit = assistant::LightIntensityUnit::RendererIntensity;
  return context;
}

TEST(AssistantLightEdit, StageReviseAndRejectKeepTheCapturedLightAndDoNotApply) {
  assistant::LightIntensityProposalController controller;
  const auto original = selectedLight();
  EXPECT_EQ(controller.status(), Status::Idle);
  EXPECT_FALSE(controller.pending());
  ASSERT_TRUE(controller.propose(original, 27.5));
  ASSERT_TRUE(controller.pending());
  EXPECT_EQ(controller.status(), Status::Pending);
  const auto staged = *controller.pending();
  EXPECT_NE(staged.id, 0u);
  EXPECT_EQ(staged.before.target, original.target);
  EXPECT_EQ(staged.before.sceneRevision, original.sceneRevision);
  EXPECT_EQ(staged.before.selectionRevision, original.selectionRevision);
  EXPECT_EQ(staged.before.lightLabel, original.lightLabel);
  EXPECT_EQ(staged.before.unit, original.unit);
  EXPECT_FLOAT_EQ(staged.before.intensity, 18.0f);
  EXPECT_FLOAT_EQ(staged.intensityAfter, 27.5f);

  ASSERT_TRUE(controller.revise(staged.id, 36.0));
  ASSERT_TRUE(controller.pending());
  const auto revised = *controller.pending();
  EXPECT_NE(revised.id, staged.id);
  EXPECT_EQ(revised.before.target, staged.before.target);
  EXPECT_EQ(revised.before.selectionRevision, staged.before.selectionRevision);
  EXPECT_FLOAT_EQ(revised.before.intensity, 18.0f);
  EXPECT_FLOAT_EQ(revised.intensityAfter, 36.0f);
  const auto mustNotApply = [](const renderer::LightEditRequest&) {
    ADD_FAILURE() << "An obsolete or rejected proposal reached the edit command.";
    return true;
  };
  EXPECT_FALSE(controller.apply(staged.id, original, mustNotApply));
  ASSERT_TRUE(controller.pending());
  EXPECT_EQ(controller.pending()->id, revised.id);
  EXPECT_TRUE(controller.reject(revised.id));
  EXPECT_EQ(controller.status(), Status::Rejected);
  EXPECT_FALSE(controller.pending());
  EXPECT_FALSE(controller.apply(revised.id, original, mustNotApply));
}

TEST(AssistantLightEdit, CapturesOnlyTheSelectedEditableLightAndItsNativeUnit) {
  const auto original = selectedLight();
  renderer::LightEditSnapshot snapshot;
  snapshot.target = original.target;
  snapshot.available = true;
  snapshot.light.id = original.target.id;
  snapshot.light.type = original.target.id.type;
  snapshot.light.source = original.target.id.source;
  snapshot.light.label = original.lightLabel;
  snapshot.light.intensity = original.intensity;
  snapshot.light.selected = true;
  const auto capture = [&] {
    return assistant::captureLightIntensityContext(snapshot, original.sceneRevision, original.selectionRevision);
  };
  const auto regular = capture();
  ASSERT_TRUE(regular);
  EXPECT_EQ(regular->target, original.target);
  EXPECT_EQ(regular->sceneRevision, original.sceneRevision);
  EXPECT_EQ(regular->selectionRevision, original.selectionRevision);
  EXPECT_FLOAT_EQ(regular->intensity, original.intensity);
  EXPECT_EQ(regular->lightLabel, original.lightLabel);
  EXPECT_EQ(regular->unit, assistant::LightIntensityUnit::RendererIntensity);
  snapshot.light.iesProfileAddress = 64;
  const auto photometric = capture();
  ASSERT_TRUE(photometric);
  EXPECT_EQ(photometric->unit, assistant::LightIntensityUnit::PhotometricMultiplier);
  snapshot.light.editable = false;
  EXPECT_FALSE(capture());
  snapshot.light.editable = true;
  snapshot.light.selected = false;
  EXPECT_FALSE(capture());
  snapshot.light.selected = true;
  snapshot.available = false;
  EXPECT_FALSE(capture());
  snapshot.available = true;
  ++snapshot.light.id.index;
  EXPECT_FALSE(capture());
}

TEST(AssistantLightEdit, AppliesExactlyOneIntensityCommitThroughTheOrdinaryCommand) {
  assistant::LightIntensityProposalController controller;
  const auto original = selectedLight();
  ASSERT_TRUE(controller.propose(original, 68.0));
  ASSERT_TRUE(controller.pending());
  const auto id = controller.pending()->id;
  ASSERT_TRUE(controller.queueApply(id));
  EXPECT_EQ(controller.status(), Status::Queued);
  EXPECT_FALSE(controller.queueApply(id));
  unsigned deliveries = 0;
  std::optional<renderer::LightEditRequest> nativeRequest;
  const auto dispatch = [&](const renderer::LightEditRequest& request) {
    ++deliveries;
    nativeRequest = request;
    // A duplicate delivered while the command is running must be stale too.
    EXPECT_FALSE(controller.apply(id, original, [&](const renderer::LightEditRequest&) {
      ADD_FAILURE() << "Re-entrant apply delivered a second native command.";
      return true;
    }));
    return true;
  };
  EXPECT_TRUE(controller.apply(id, original, dispatch));
  EXPECT_EQ(controller.status(), Status::Applied);
  EXPECT_FALSE(controller.pending());
  EXPECT_FALSE(controller.apply(id, original, dispatch));
  EXPECT_EQ(deliveries, 1u);
  ASSERT_TRUE(nativeRequest);
  EXPECT_EQ(nativeRequest->target, original.target);
  EXPECT_EQ(nativeRequest->phase, renderer::LightEditPhase::Commit);
  EXPECT_EQ(nativeRequest->gesture, 0u);
  EXPECT_EQ(nativeRequest->patch.fields, renderer::LightEditFieldBit(renderer::LightEditField::Intensity));
  EXPECT_FLOAT_EQ(nativeRequest->patch.values.intensity, 68.0f);
}

TEST(AssistantLightEdit, RejectsInvalidAndNoOpNumericValuesWithoutClamping) {
  const auto original = selectedLight();
  EXPECT_EQ(assistant::kMinLightIntensity, 0);
  EXPECT_EQ(assistant::kMaxLightIntensity, 100000);
  for (const auto invalid : {-0.001, 100000.01, std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity(), double(original.intensity)}) {
    assistant::LightIntensityProposalController controller;
    EXPECT_FALSE(controller.propose(original, invalid)) << invalid;
    EXPECT_FALSE(controller.pending()) << invalid;
  }
  for (const auto bound : {assistant::kMinLightIntensity, assistant::kMaxLightIntensity}) {
    assistant::LightIntensityProposalController controller;
    ASSERT_TRUE(controller.propose(original, bound)) << bound;
    ASSERT_TRUE(controller.pending());
    EXPECT_FLOAT_EQ(controller.pending()->intensityAfter, static_cast<float>(bound));
  }
}

TEST(AssistantLightEdit, RevisionSelectionAndTargetReplacementInvalidateThePreview) {
  const auto original = selectedLight();
  auto selectedElsewhere = original;
  ++selectedElsewhere.selectionRevision; // Includes away and back to the same target.
  auto editedManually = original;
  ++editedManually.target.revision;
  auto newerIntensity = original;
  newerIntensity.intensity = 31.0f;
  auto reusedOrdinal = original;
  ++reusedOrdinal.target.incarnation;
  auto replacedModel = original;
  ++replacedModel.sceneRevision.graph;
  ++replacedModel.target.assetIdentity;
  auto geometryChanged = original;
  ++geometryChanged.sceneRevision.geometry;
  auto materialChanged = original;
  ++materialChanged.sceneRevision.material;
  auto bimChanged = original;
  ++bimChanged.sceneRevision.bim;
  const auto mustNotApply = [](const renderer::LightEditRequest&) {
    ADD_FAILURE() << "A stale preview reached the edit command.";
    return true;
  };
  for (const auto& current : {std::optional<assistant::LightIntensityContext>{selectedElsewhere},
                              std::optional<assistant::LightIntensityContext>{editedManually},
                              std::optional<assistant::LightIntensityContext>{newerIntensity},
                              std::optional<assistant::LightIntensityContext>{reusedOrdinal},
                              std::optional<assistant::LightIntensityContext>{replacedModel},
                              std::optional<assistant::LightIntensityContext>{geometryChanged},
                              std::optional<assistant::LightIntensityContext>{materialChanged},
                              std::optional<assistant::LightIntensityContext>{bimChanged},
                              std::optional<assistant::LightIntensityContext>{}}) {
    assistant::LightIntensityProposalController refreshed;
    ASSERT_TRUE(refreshed.propose(original, 47.0));
    ASSERT_TRUE(refreshed.pending());
    const auto id = refreshed.pending()->id;
    refreshed.revalidate(current);
    EXPECT_EQ(refreshed.status(), Status::Stale);
    EXPECT_FALSE(refreshed.pending());
    EXPECT_FALSE(refreshed.apply(id, original, mustNotApply));

    assistant::LightIntensityProposalController atApply;
    ASSERT_TRUE(atApply.propose(original, 47.0));
    ASSERT_TRUE(atApply.pending());
    EXPECT_FALSE(atApply.apply(atApply.pending()->id, current, mustNotApply));
    EXPECT_EQ(atApply.status(), Status::Stale);
    EXPECT_FALSE(atApply.pending());
  }
}

TEST(AssistantLightEdit, ClosingDiscardsAQueuedApplyAndInvalidRevisionRequiresFreshReview) {
  assistant::LightIntensityProposalController controller;
  const auto original = selectedLight();
  ASSERT_TRUE(controller.propose(original, 27.0));
  ASSERT_TRUE(controller.pending());
  const auto id = controller.pending()->id;
  const auto mustNotApply = [](const renderer::LightEditRequest&) {
    ADD_FAILURE() << "An invalid revision or closed preview reached the native edit command.";
    return true;
  };
  EXPECT_FALSE(controller.revise(id, -1.0));
  EXPECT_EQ(controller.status(), Status::Invalid);
  EXPECT_FALSE(controller.queueApply(id));
  EXPECT_FALSE(controller.apply(id, original, mustNotApply));
  ASSERT_TRUE(controller.revise(id, 28.0));
  ASSERT_TRUE(controller.pending());
  const auto corrected = controller.pending()->id;
  EXPECT_NE(corrected, id);
  ASSERT_TRUE(controller.queueApply(corrected));
  controller.close();
  EXPECT_FALSE(controller.pending());
  EXPECT_FALSE(controller.apply(corrected, original, mustNotApply));
}

TEST(AssistantLightEdit, FailedNativeCommandCannotBeRetriedByTheSameApplyIntent) {
  assistant::LightIntensityProposalController controller;
  const auto original = selectedLight();
  ASSERT_TRUE(controller.propose(original, 27.0));
  ASSERT_TRUE(controller.pending());
  const auto id = controller.pending()->id;
  unsigned deliveries = 0;
  const auto dispatch = [&](const renderer::LightEditRequest&) {
    ++deliveries;
    return false;
  };
  EXPECT_FALSE(controller.apply(id, original, dispatch));
  EXPECT_EQ(controller.status(), Status::Failed);
  EXPECT_FALSE(controller.pending());
  EXPECT_FALSE(controller.apply(id, original, dispatch));
  EXPECT_EQ(deliveries, 1u);
}

} // namespace
