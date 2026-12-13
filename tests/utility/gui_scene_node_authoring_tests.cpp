#include <Container/utility/GuiManager.h>

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using container::ui::GuiManager;
using container::ui::SceneNodeAuthoringAction;
using container::ui::SceneNodeAuthoringRequest;

TEST(ReviewSceneObjectControls, QueuedOccurrenceEditRetainsOriginalIdentityAndDisplayedRevision) {
  using Action = container::ui::ReviewSceneObjectAction;
  GuiManager gui;
  auto& controls = gui.reviewSceneObjectControls();
  controls.select(89);
  controls.setHistoryState(true, true, 12);
  EXPECT_TRUE(controls.historyAvailability().canUndo);
  EXPECT_TRUE(controls.historyAvailability().canRedo);
  container::util::ReviewObjectOccurrence selection{.target = {.occurrence = "bim/wall-1"}, .providerIdentity = 17};
  controls.submitRequest({.action = Action::RebindToOccurrence, .node = {.id = 89}, .occurrence = selection});
  selection.target.occurrence = "bim/wall-2";
  ++selection.providerIdentity;
  EXPECT_FALSE(controls.historyAvailability().canUndo);
  EXPECT_FALSE(controls.historyAvailability().canRedo);
  controls.select(90);
  controls.setHistoryState(false, true, 13);
  const auto pending = controls.consumeRequests();
  ASSERT_EQ(pending.size(), 1u);
  EXPECT_EQ(pending.front().action, Action::RebindToOccurrence);
  EXPECT_EQ(pending.front().node.id, 89u);
  EXPECT_EQ(pending.front().expectedRevision, 12u);
  ASSERT_TRUE(pending.front().occurrence);
  EXPECT_EQ(pending.front().occurrence->target.occurrence, "bim/wall-1");
  EXPECT_EQ(pending.front().occurrence->providerIdentity, 17u);
  EXPECT_EQ(controls.selectedNode(), 90u);
  EXPECT_FALSE(controls.historyAvailability().canUndo);
  EXPECT_TRUE(controls.historyAvailability().canRedo);
  EXPECT_TRUE(controls.consumeRequests().empty());
}

TEST(ReviewSceneObjectControls, ReplayGuardsAreNeverReplacedWithTheLatestRevision) {
  using Action = container::ui::ReviewSceneObjectAction;
  GuiManager gui;
  auto& controls = gui.reviewSceneObjectControls();
  controls.setHistoryState(false, true, 73);
  controls.submitRequest({.action = Action::Update, .node = {.id = 89, .name = "Prior document"},
                          .expectedRevision = 0});
  controls.submitRequest({.action = Action::Delete, .node = {.id = 89}, .expectedRevision = 72});
  controls.submitRequest({.action = Action::Redo});
  controls.setHistoryState(true, false, 74);
  const auto edits = controls.consumeRequests();
  ASSERT_EQ(edits.size(), 3u);
  EXPECT_EQ(edits[0].expectedRevision, 0u);
  EXPECT_EQ(edits[0].node.name, "Prior document");
  EXPECT_EQ(edits[1].expectedRevision, 72u);
  EXPECT_EQ(edits[2].expectedRevision, 73u);
}

TEST(GuiSceneNodeAuthoring, QueuesExactUtf8IdentityAndTargetWithoutAnImGuiContext) {
  GuiManager gui;
  EXPECT_FALSE(gui.consumeSceneNodeAuthoringRequest());
  gui.queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::Rename, 37, 12,
                                      "Fa\xc3\xa7" "ade \xe6\x9d\xb1", 51});
  const auto request = gui.consumeSceneNodeAuthoringRequest();
  ASSERT_TRUE(request);
  EXPECT_EQ(request->action, SceneNodeAuthoringAction::Rename);
  EXPECT_EQ(request->graphIdentity, 37u);
  EXPECT_EQ(request->node, 12u);
  EXPECT_EQ(request->nodeIncarnation, 51u);
  EXPECT_EQ(request->name, "Fa\xc3\xa7" "ade \xe6\x9d\xb1");
  EXPECT_FALSE(gui.consumeSceneNodeAuthoringRequest());
}

TEST(GuiSceneNodeAuthoring, RejectedReplacementPreservesThePendingEdit) {
  GuiManager gui;
  gui.queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::CreateEmpty, 9, 0, "Empty child", 21});
  for (const auto& request : {
      SceneNodeAuthoringRequest{SceneNodeAuthoringAction::Rename, 9, 1, "   ", 31},
      SceneNodeAuthoringRequest{SceneNodeAuthoringAction::Rename, 0, 1, "Valid", 31},
      SceneNodeAuthoringRequest{SceneNodeAuthoringAction::Rename, 9, 1, "Valid", 0},
      SceneNodeAuthoringRequest{SceneNodeAuthoringAction::Rename, 9,
          std::numeric_limits<uint32_t>::max(), "Valid", 31},
      SceneNodeAuthoringRequest{static_cast<SceneNodeAuthoringAction>(127), 9, 1, "Valid", 31}}) {
    EXPECT_THROW(gui.queueSceneNodeAuthoringRequest(request), std::invalid_argument);
  }
  const auto request = gui.consumeSceneNodeAuthoringRequest();
  ASSERT_TRUE(request);
  EXPECT_EQ(request->action, SceneNodeAuthoringAction::CreateEmpty);
  EXPECT_EQ(request->graphIdentity, 9u);
  EXPECT_EQ(request->node, 0u);
  EXPECT_EQ(request->nodeIncarnation, 21u);
  EXPECT_EQ(request->name, "Empty child");
}

TEST(GuiSceneNodeAuthoring, DeleteTargetsRetainedIdentityWithoutInventingANewLabel) {
  GuiManager gui;
  gui.queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::DeleteSubtree, 19, 7, {}, 35});
  const auto request = gui.consumeSceneNodeAuthoringRequest();
  ASSERT_TRUE(request);
  EXPECT_EQ(request->action, SceneNodeAuthoringAction::DeleteSubtree);
  EXPECT_EQ(request->graphIdentity, 19u);
  EXPECT_EQ(request->node, 7u);
  EXPECT_EQ(request->nodeIncarnation, 35u);
  EXPECT_TRUE(request->name.empty());
  EXPECT_FALSE(gui.consumeSceneNodeAuthoringRequest());
}

TEST(GuiSceneNodeAuthoring, DuplicateAcceptsDefaultOrExactNameAndRejectsInvalidReplacement) {
  GuiManager gui;
  gui.queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::DuplicateSubtree,31,4,{},57});
  for(const auto& invalid:std::vector<std::string>{"  ","bad\nlabel",std::string(4097,'x')})
    EXPECT_THROW(gui.queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::DuplicateSubtree,31,4,invalid,57}),
        std::invalid_argument);
  auto request=gui.consumeSceneNodeAuthoringRequest();
  ASSERT_TRUE(request); EXPECT_TRUE(request->name.empty());
  EXPECT_EQ(request->action,SceneNodeAuthoringAction::DuplicateSubtree);
  EXPECT_EQ(request->graphIdentity,31u); EXPECT_EQ(request->node,4u);
  gui.queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::DuplicateSubtree,31,4,"Copy \xE6\x9D\xB1",57});
  request=gui.consumeSceneNodeAuthoringRequest();
  ASSERT_TRUE(request); EXPECT_EQ(request->name,"Copy \xE6\x9D\xB1");
  EXPECT_FALSE(gui.consumeSceneNodeAuthoringRequest());
}
} // namespace
