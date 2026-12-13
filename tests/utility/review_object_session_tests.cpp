#include "Container/utility/ReviewObjectSession.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>

namespace {
using namespace container::util;
using Op = ReviewObjectOperation;
using Outcome = ReviewObjectOutcome;
using Node = ReviewSceneNode;
using Kind = ReviewSceneNodeKind;
using Asset = ReviewSceneAsset;

Node note(std::string text = "Check access") {
  return {.name = "Field note", .kind = Kind::Note, .text = std::move(text)};
}

Asset recording(char digest) {
  return {.id = "recording", .kind = ReviewSceneAssetKind::VideoFile, .path = "camera.mp4",
          .fingerprint = {std::string(64, digest), 321}};
}

struct ReviewObjects : testing::Test {
  ReviewObjectSession session;

  Outcome run(Op op, Node node = {}) {
    return session.apply({.operation = op, .expectedRevision = session.revision(), .node = std::move(node)}).outcome;
  }

  Outcome addCamera(char digest) {
    return session.apply({.operation = Op::CommitRecording, .expectedRevision = session.revision(),
                          .asset = recording(digest)}).outcome;
  }

  ReviewObjectOccurrence occurrence() const {
    return {.target = {.sourceKey = "site", .revision = {std::string(64, 'a'), 42}, .occurrence = "bim/wall-1"},
            .frame = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 12, 0, 0, 1}, .providerIdentity = 42};
  }

  void checkPreserved(ReviewObjectCommand command, Outcome outcome,
                      std::optional<ReviewObjectOccurrence> current = {}) {
    const auto doc = session.document();
    const auto revision = session.revision();
    const auto selection = session.selected();
    const bool dirty = session.dirty(), undo = session.canUndo(), redo = session.canRedo();
    const auto result = session.apply(std::move(command), current);
    EXPECT_EQ(result.outcome, outcome) << result.message;
    EXPECT_EQ(result.selected, selection);
    EXPECT_EQ(result.revision, revision);
    EXPECT_EQ(session.document(), doc);
    EXPECT_EQ(session.dirty(), dirty);
    EXPECT_EQ(session.canUndo(), undo);
    EXPECT_EQ(session.canRedo(), redo);
  }
};

TEST_F(ReviewObjects, InterleavedRecordingSurvivesAttachmentUndoAndRedoAndSaveBoundary) {
  auto value = note();
  value.localTransform[12] = 15;
  ASSERT_EQ(run(Op::Create, value), Outcome::Applied);
  const auto saved = session.document().nodes.front();
  const auto target = occurrence();
  ASSERT_EQ(session.apply({.operation = Op::Attach, .expectedRevision = session.revision(),
                           .node = saved, .occurrence = target}, target).outcome, Outcome::Applied);
  const auto bound = session.document().nodes.front();
  ASSERT_TRUE(bound.attachment);
  EXPECT_EQ(bound.localTransform[12], 3);
  EXPECT_EQ(bound.attachment->fallbackWorld, saved.localTransform);
  ASSERT_EQ(addCamera('a'), Outcome::Applied);
  session.markSaved();
  EXPECT_FALSE(session.dirty());
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_TRUE(session.dirty());
  EXPECT_EQ(session.document().nodes.front(), saved);
  EXPECT_EQ(session.document().assets, std::vector{recording('a')});
  ASSERT_EQ(run(Op::Redo), Outcome::Applied);
  EXPECT_FALSE(session.dirty());
  EXPECT_EQ(session.document().nodes.front(), bound);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  ASSERT_EQ(addCamera('b'), Outcome::Applied);
  ASSERT_EQ(run(Op::Redo), Outcome::Applied);
  EXPECT_EQ(session.document().assets, std::vector{recording('b')});
  EXPECT_EQ(session.document().nodes.front(), bound);
  EXPECT_TRUE(session.dirty());
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_TRUE(session.document().nodes.empty());
  EXPECT_EQ(session.document().assets, std::vector{recording('b')});
}

TEST_F(ReviewObjects, RejectsStaleRevisionSelectionReusedIdentityAndOccurrenceChanges) {
  ASSERT_EQ(run(Op::Create, note()), Outcome::Applied);
  const auto original = session.document();
  const auto id = *session.selected();
  const auto old = ReviewObjectCommand{.operation = Op::Delete, .expectedRevision = session.revision(),
                                       .node = {.id = id}};
  ASSERT_EQ(run(Op::Duplicate, {.id = id}), Outcome::Applied);
  EXPECT_NE(session.selected(), id);
  checkPreserved({.operation = Op::Delete, .expectedRevision = session.revision(), .node = {.id = id}}, Outcome::Stale);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_EQ(session.selected(), id);
  checkPreserved(old, Outcome::Stale);
  session.restore(original);
  ASSERT_TRUE(session.select(id));
  checkPreserved(old, Outcome::Stale);
  EXPECT_FALSE(session.canUndo());
  EXPECT_FALSE(session.canRedo());
  const auto command = ReviewObjectCommand{.operation = Op::Attach, .expectedRevision = session.revision(),
                                           .node = {.id = id}, .occurrence = occurrence()};
  auto live = occurrence();
  ++live.providerIdentity;
  checkPreserved(command, Outcome::Stale, live);
  live = occurrence();
  live.target.revision.digest[0] = 'b';
  checkPreserved(command, Outcome::Stale, live);
  live = occurrence();
  live.target.occurrence = "bim/wall-2";
  checkPreserved(command, Outcome::Stale, live);
  live = occurrence();
  live.frame[12] = 13;
  checkPreserved(command, Outcome::Stale, live);
  checkPreserved(command, Outcome::Stale);
}

TEST_F(ReviewObjects, InvalidPlacementAndUnknownInstanceCannotDisplaceAnExistingBinding) {
  ASSERT_EQ(run(Op::Create, note()), Outcome::Applied);
  auto target = occurrence();
  auto command = ReviewObjectCommand{.operation = Op::Attach, .expectedRevision = session.revision(),
                                     .node = {.id = *session.selected()}, .occurrence = target};
  ASSERT_EQ(session.apply(command, target).outcome, Outcome::Applied);
  command.operation = Op::Rebind;
  command.expectedRevision = session.revision();
  target.frame[0] = 0;
  command.occurrence = target;
  checkPreserved(command, Outcome::Rejected, target);
  target = occurrence();
  target.target.instance = 77;
  command.occurrence = target;
  checkPreserved(command, Outcome::Stale, target);
  target = occurrence();
  target.target.occurrence = "bim/wall-2";
  target.frame[12] = -4;
  command.occurrence = target;
  ASSERT_EQ(session.apply(command, target).outcome, Outcome::Applied);
  auto node = session.document().nodes.front();
  ASSERT_TRUE(node.attachment);
  EXPECT_EQ(node.attachment->occurrence, "bim/wall-2");
  EXPECT_EQ(node.localTransform[12], 4);
  node.localTransform[12] += 3;
  ASSERT_EQ(run(Op::Update, node), Outcome::Applied);
  ASSERT_EQ(run(Op::Detach, node), Outcome::Applied);
  EXPECT_FALSE(session.document().nodes.front().attachment);
  EXPECT_EQ(session.document().nodes.front().localTransform[12], 3);
}

TEST_F(ReviewObjects, RebindingToResolvedScaledOccurrenceDoesNotRoundTripOrLoseRedo) {
  auto placed = note();
  placed.id = 22;
  auto target = occurrence();
  target.frame[0] = 5;
  target.frame[12] = 0;
  placed.attachment = target.target;
  placed.localTransform[12] = 0.3;
  placed.attachment->fallbackWorld = target.frame;
  placed.attachment->fallbackWorld[12] = 1.5;
  session.restore({.nodes = {placed}});
  ASSERT_TRUE(session.select(placed.id));
  ASSERT_EQ(run(Op::Duplicate, placed), Outcome::Applied);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  ASSERT_TRUE(session.canRedo());
  checkPreserved({.operation = Op::Rebind, .expectedRevision = session.revision(),
                  .node = placed, .occurrence = target}, Outcome::Unchanged, target);
}

TEST_F(ReviewObjects, ReopeningAtAnotherNativePlacementDoesNotCreateAnAuthoredEdit) {
  auto placed = note();
  placed.id = 22;
  placed.attachment = occurrence().target;
  session.restore({.nodes = {placed}});
  const auto revision = session.revision();
  auto pose = placed.localTransform;
  pose[12] = 3;
  session.observeFallback(0, pose);
  EXPECT_FALSE(session.dirty());
  EXPECT_EQ(session.revision(), revision);
  ASSERT_TRUE(session.select(placed.id));
  placed.text = "Updated after reopen";
  ASSERT_EQ(run(Op::Update, placed), Outcome::Applied);
  EXPECT_TRUE(session.dirty());
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_FALSE(session.dirty());
  EXPECT_EQ(session.document().nodes.front().attachment->fallbackWorld, pose);
}

TEST_F(ReviewObjects, ReparentAndDeletePreserveWorldAndRestoreSelections) {
  auto root = note("root");
  root.localTransform[12] = 12;
  ASSERT_EQ(run(Op::Create, root), Outcome::Applied);
  const auto parent = *session.selected();
  auto value = note("child");
  value.localTransform[12] = 22;
  ASSERT_EQ(run(Op::Create, value), Outcome::Applied);
  const auto child = *session.selected();
  value = session.document().nodes.back();
  value.parent = parent;
  ASSERT_EQ(run(Op::Update, value), Outcome::Applied);
  EXPECT_EQ(session.document().nodes.back().localTransform[12], 10);
  ASSERT_TRUE(session.select(parent));
  auto cycle = session.document().nodes.front();
  cycle.parent = child;
  checkPreserved({.operation = Op::Update, .expectedRevision = session.revision(), .node = cycle}, Outcome::Rejected);
  ASSERT_EQ(run(Op::Delete, {.id = parent}), Outcome::Applied);
  EXPECT_FALSE(session.selected());
  EXPECT_EQ(session.document().nodes.front().id, child);
  EXPECT_EQ(session.document().nodes.front().localTransform[12], 22);
  EXPECT_FALSE(session.document().nodes.front().parent);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_EQ(session.selected(), parent);
  EXPECT_EQ(session.document().nodes.back().parent, parent);
  EXPECT_EQ(session.document().nodes.back().localTransform[12], 10);
}

TEST_F(ReviewObjects, DraftCancelNoOpAndInvalidEditsKeepRedoUntilSuccessfulBranch) {
  ASSERT_EQ(run(Op::Create, note()), Outcome::Applied);
  session.markSaved();
  auto value = session.document().nodes.front();
  ASSERT_EQ(run(Op::Duplicate, value), Outcome::Applied);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  ASSERT_TRUE(session.canRedo());
  ASSERT_FALSE(session.dirty());
  const auto revision = session.revision();
  checkPreserved({.operation = Op::Cancel, .expectedRevision = revision}, Outcome::Canceled);
  checkPreserved({.operation = Op::Update, .expectedRevision = revision, .node = value}, Outcome::Unchanged);
  value.localTransform[0] = std::numeric_limits<double>::quiet_NaN();
  checkPreserved({.operation = Op::Update, .expectedRevision = revision, .node = value}, Outcome::Rejected);
  value.localTransform[0] = 1;
  value.parent = 77;
  checkPreserved({.operation = Op::Update, .expectedRevision = revision, .node = value}, Outcome::Rejected);
  value.parent.reset();
  value.text = "moved";
  ASSERT_EQ(run(Op::Update, value), Outcome::Applied);
  EXPECT_FALSE(session.canRedo());
  EXPECT_TRUE(session.dirty());
  EXPECT_EQ(run(Op::Redo), Outcome::Unchanged);
}

TEST_F(ReviewObjects, ExistingAssetPickerValidatesReferencesAndUndoesOnlyTheChangedAsset) {
  const Asset first{.id = "a", .kind = ReviewSceneAssetKind::Image, .path = "a.png",
                    .fingerprint = {std::string(64, 'a'), 543}, .width = 16, .height = 8};
  auto second = first;
  second.id = "b";
  second.path = "b.png";
  const Asset other{.id = "other", .kind = ReviewSceneAssetKind::Gltf, .path = "model.glb",
                    .fingerprint = {std::string(64, 'b'), 123}};
  Node panel{.id = 1, .name = "Photo", .kind = Kind::Image, .asset = first.id};
  const ReviewSceneObjects original{.assets = {first, second, other}, .nodes = {panel}};
  session.restore(original);
  ASSERT_TRUE(session.select(panel.id));
  checkPreserved({.operation = Op::Update, .expectedRevision = session.revision(), .node = panel}, Outcome::Unchanged);
  panel.asset = other.id;
  checkPreserved({.operation = Op::Update, .expectedRevision = session.revision(), .node = panel}, Outcome::Rejected);
  panel.asset = "missing";
  checkPreserved({.operation = Op::Update, .expectedRevision = session.revision(), .node = panel}, Outcome::Rejected);
  panel.asset = second.id;
  ASSERT_EQ(run(Op::Update, panel), Outcome::Applied);
  EXPECT_EQ(session.document().assets, (std::vector{second, other}));
  EXPECT_EQ(session.document().nodes.front(), panel);
  ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_EQ(session.document(), original);
  EXPECT_FALSE(session.dirty());
  ASSERT_EQ(run(Op::Redo), Outcome::Applied);
  EXPECT_EQ(session.document().nodes.front().asset, second.id);
  ASSERT_EQ(run(Op::Duplicate, panel), Outcome::Applied);
  ASSERT_EQ(run(Op::Delete, {.id = *session.selected()}), Outcome::Applied);
  EXPECT_EQ(session.document().assets, (std::vector{second, other}));
}

TEST_F(ReviewObjects, BoundedHistoryEvictsOldestAndFailedRestorePreservesSession) {
  ASSERT_EQ(run(Op::Create, note()), Outcome::Applied);
  auto value = session.document().nodes.front();
  for (int i = 0; i < 30; ++i) {
    value.text = std::to_string(i);
    ASSERT_EQ(run(Op::Update, value), Outcome::Applied);
  }
  const auto revision = session.revision();
  value.parent = value.id;
  EXPECT_THROW(session.restore({.nodes = {value}}), std::invalid_argument);
  EXPECT_EQ(session.revision(), revision);
  for (int i = 0; i < 24; ++i) ASSERT_EQ(run(Op::Undo), Outcome::Applied);
  EXPECT_EQ(session.document().nodes.front().text, "5");
  EXPECT_FALSE(session.canUndo());
  EXPECT_TRUE(session.canRedo());
}
} // namespace
