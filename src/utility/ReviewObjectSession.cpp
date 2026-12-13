#include "Container/utility/ReviewObjectSession.h"
#include "Container/utility/ReviewObjectPlacement.h"

#include <glm/gtc/matrix_inverse.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <utility>

namespace container::util {
namespace {
namespace fs = std::filesystem;
using Objects = ReviewSceneObjects;
using Asset = ReviewSceneAsset;
using AssetKind = ReviewSceneAssetKind;
using Node = ReviewSceneNode;
using Kind = ReviewSceneNodeKind;
using Id = std::uint64_t;
using Operation = ReviewObjectOperation;
using Outcome = ReviewObjectOutcome;
using review::matrix;
using review::elements;

constexpr std::size_t maxHistoryStates = 24;
constexpr uint64_t maxHistoryBytes = 32ull * 1024 * 1024;

Id nextRevision() {
  static std::atomic<Id> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

bool recordingAsset(AssetKind kind) {
  return kind == AssetKind::VideoFile || kind == AssetKind::CameraSession;
}

void releaseAsset(Objects& document, const std::string& id) {
  if (std::ranges::any_of(document.nodes, [&](const Node& node) { return node.asset == id; })) return;
  std::erase_if(document.assets, [&](const Asset& asset) {
    return asset.id == id && !recordingAsset(asset.kind);
  });
}

std::uint64_t snapshotBytes(const Objects& document) {
  std::uint64_t bytes{};
  for (const auto& node : document.nodes) {
    bytes += sizeof(node) + node.name.size() + node.text.size() + node.vertices.size() * sizeof(node.vertices[0]) +
        (node.asset ? node.asset->size() : 0);
    if (node.video) bytes += node.video->robotId.size() + node.video->cameraId.size();
    if (node.attachment)
      bytes += node.attachment->sourceKey.size() + node.attachment->occurrence.size() + node.attachment->revision.digest.size();
  }
  for (const auto& asset : document.assets) {
    bytes += sizeof(asset) + asset.id.size() + asset.path.native().size() * sizeof(fs::path::value_type) +
        asset.fingerprint.digest.size();
    for (const auto& dependency : asset.dependencies)
      bytes += sizeof(dependency) + dependency.path.native().size() * sizeof(fs::path::value_type) +
          dependency.fingerprint.digest.size();
  }
  return bytes;
}

void validate(const Objects& next) {
  ValidateReviewSceneObjects(next);
  (void)review::placements(next);
}

// The provider resamples fallbackWorld when a model moves or reopens at a
// different native pose. The persistent binding and its local transform are
// authored. Following an unchanged binding is independent of object history.
bool authoredChange(const Objects& next, const Objects& saved) {
  if (next.assets != saved.assets || next.nodes.size() != saved.nodes.size()) return true;
  for (std::size_t i = 0; i < next.nodes.size(); ++i) {
    const auto& node = next.nodes[i];
    if (node == saved.nodes[i]) continue;
    if (!node.attachment || !saved.nodes[i].attachment) return true;
    auto prior = saved.nodes[i];
    prior.attachment->fallbackWorld = node.attachment->fallbackWorld;
    if (node != prior) return true;
  }
  return false;
}

Id allocateId(Id last) {
  using namespace std::chrono;
  if (last == (std::numeric_limits<Id>::max)()) throw std::invalid_argument("The object ID range is exhausted.");
  const auto clock = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
  return std::max(last + 1, clock > 0 ? static_cast<Id>(clock) : Id{1});
}

void update(Node& found, Node value, const Objects& original) {
  if (value.kind != found.kind) throw std::invalid_argument("Object types are fixed.");
  if (value.asset != found.asset && found.kind != Kind::Image && found.kind != Kind::Model)
    throw std::invalid_argument("Only image and model nodes can switch existing assets.");
  value.attachment = found.attachment;
  if (value.attachment && value.localTransform != found.localTransform) {
    // Editing an unresolved attachment retains its last observed frame.
    const auto frame = matrix(found.attachment->fallbackWorld) * glm::affineInverse(matrix(found.localTransform));
    value.attachment->fallbackWorld = elements(frame * matrix(value.localTransform));
  }
  if (value.parent != found.parent && value.localTransform == found.localTransform) {
    const auto poses = review::placements(original);
    if (value.parent && !poses.contains(*value.parent))
      throw std::invalid_argument("Choose a parent in the current project.");
    const auto parent = value.parent ? poses.at(*value.parent).world : glm::dmat4(1.0);
    value.localTransform = elements(glm::affineInverse(parent) * poses.at(value.id).world);
  }
  found = std::move(value);
}

bool matchesModel(const Objects& document, const ReviewSceneAttachment& target) {
  if (!target.instance) return true;
  const auto model = std::ranges::find(document.nodes, *target.instance, &Node::id);
  const auto asset = std::ranges::find(document.assets, target.sourceKey, &Asset::id);
  return model != document.nodes.end() && model->kind == Kind::Model && model->asset == target.sourceKey &&
      asset != document.assets.end() && ReviewSceneAssetRevision(*asset) == target.revision;
}

} // namespace

ReviewObjectSession::ReviewObjectSession() : revision_(nextRevision()) {}

bool ReviewObjectSession::select(std::optional<Id> id) {
  if (id && std::ranges::find(document_.nodes, *id, &Node::id) == document_.nodes.end()) return false;
  selected_ = id;
  return true;
}

void ReviewObjectSession::markSaved() {
  auto saved = document_;
  saved_ = std::move(saved);
  dirty_ = false;
}

void ReviewObjectSession::restore(Objects next) {
  validate(next);
  auto saved = next;
  for (const auto& node : next.nodes) maxId_ = std::max(maxId_, node.id);
  document_ = std::move(next);
  saved_ = std::move(saved);
  dirty_ = false;
  undo_.clear();
  redo_.clear();
  recordingRevisions_.clear();
  selected_.reset();
  revision_ = nextRevision();
}

void ReviewObjectSession::observeFallback(std::size_t index, const std::array<double, 16>& world) {
  auto& node = document_.nodes.at(index);
  if (!node.attachment || InspectReviewScenePlacement(world) != ReviewScenePlacementIssue::None)
    throw std::invalid_argument("Expected a valid occurrence world transform.");
  node.attachment->fallbackWorld = world;
}

void ReviewObjectSession::observeVideoPosition(std::size_t index, std::int64_t position) {
  auto& video = document_.nodes.at(index).video;
  if (!video) throw std::invalid_argument("Expected a video panel.");
  video->positionNs = position;
}

void ReviewObjectSession::remember(History& history) const {
  const auto bytes = snapshotBytes(document_);
  Id total = bytes;
  for (const auto& entry : history) total += entry.bytes;
  history.push_back({document_, selected_, revision_, bytes});
  while (history.size() > 1 && (history.size() > maxHistoryStates || total > maxHistoryBytes)) {
    total -= history.front().bytes;
    history.pop_front();
  }
}

void ReviewObjectSession::restoreHistory(History& from, History& to) {
  const auto& entry = from.back();
  auto next = entry.document;
  // Camera workspace changes are outside object history. Retain additions
  // and same-ID recording replacements committed after this snapshot.
  for (const auto& asset : document_.assets) {
    if (!recordingAsset(asset.kind)) continue;
    const auto found = std::ranges::find(next.assets, asset.id, &Asset::id);
    if (found == next.assets.end()) next.assets.push_back(asset);
    else if (const auto changed = recordingRevisions_.find(asset.id);
             changed != recordingRevisions_.end() && changed->second > entry.revision) {
      if (found->kind != asset.kind) throw std::invalid_argument("A recording conflicts with an older asset ID.");
      *found = asset;
    }
  }
  validate(next);
  const bool changed = authoredChange(next, saved_);
  remember(to);
  selected_ = entry.selected;
  document_ = std::move(next);
  dirty_ = changed;
  from.pop_back();
  revision_ = nextRevision();
}

ReviewObjectResult ReviewObjectSession::result(Outcome outcome, std::string message) const {
  return {outcome, std::move(message), revision_, selected_};
}

ReviewObjectResult ReviewObjectSession::apply(ReviewObjectCommand command,
                                             const std::optional<ReviewObjectOccurrence>& current) {
  if (revision_ != command.expectedRevision)
    return result(Outcome::Stale, "The review document changed. Refresh the selection before editing.");
  const auto action = command.operation;
  if (action == Operation::Cancel) return result(Outcome::Canceled);
  try {
    if (action == Operation::Undo || action == Operation::Redo) {
      const bool undo = action == Operation::Undo;
      if (undo ? !canUndo() : !canRedo()) return result(Outcome::Unchanged);
      restoreHistory(undo ? undo_ : redo_, undo ? redo_ : undo_);
      return result(Outcome::Applied);
    }
    auto& node = command.node;
    auto selection = selected_;
    auto next = document_;
    auto last = maxId_;
    if (action == Operation::CommitRecording) {
      if (!command.asset || !recordingAsset(command.asset->kind))
        return result(Outcome::Rejected, "Choose a recorded video or camera session.");
      const auto& asset = *command.asset;
      const auto found = std::ranges::find(next.assets, asset.id, &Asset::id);
      if (found == next.assets.end()) next.assets.push_back(asset);
      else {
        if (found->kind != asset.kind) return result(Outcome::Rejected, "A project asset cannot change its type.");
        if (*found == asset) return result(Outcome::Unchanged);
        *found = asset;
      }
      validate(next);
      const bool changed = authoredChange(next, saved_);
      const auto revision = nextRevision();
      recordingRevisions_.insert_or_assign(asset.id, revision);
      document_ = std::move(next);
      dirty_ = changed;
      revision_ = revision;
      return result(Outcome::Applied);
    }
    if (action == Operation::Create) {
      if (node.attachment) return result(Outcome::Rejected, "Attach to a verified occurrence after creating the overlay.");
      selection = node.id = last = allocateId(last);
      if (command.asset) {
        auto& asset = *command.asset;
        if (asset.id.empty()) asset.id = std::to_string(node.id);
        node.asset = asset.id;
        next.assets.push_back(std::move(asset));
      }
      next.nodes.push_back(std::move(node));
    } else {
      if (!selected_ || node.id != *selected_) return result(Outcome::Stale, "The selected object changed.");
      auto found = std::ranges::find(next.nodes, node.id, &Node::id);
      if (found == next.nodes.end()) return result(Outcome::Stale, "Select an authored object.");
      const auto previousAssetId = found->asset;
      switch (action) {
        case Operation::ReplaceAsset: {
          if (!command.previousAsset || !command.asset || found->asset != command.previousAsset->id ||
              command.asset->id != command.previousAsset->id || command.asset->kind != command.previousAsset->kind)
            return result(Outcome::Rejected, "Choose a replacement of the same asset type and ID.");
          const auto asset = std::ranges::find(next.assets, *found->asset, &Asset::id);
          if (asset == next.assets.end() || *asset != *command.previousAsset)
            return result(Outcome::Stale, "The asset changed after inspection. Inspect the replacement again.");
          *asset = std::move(*command.asset);
          break;
        }
        case Operation::Attach:
        case Operation::Rebind: {
          if (found->kind == Kind::Model || !command.occurrence ||
              found->attachment.has_value() != (action == Operation::Rebind))
            return result(Outcome::Rejected, "Select a model occurrence in the viewport before binding this overlay.");
          if (!current || *current != *command.occurrence || !matchesModel(document_, current->target))
            return result(Outcome::Stale, "The selected occurrence or its source revision changed.");
          if (InspectReviewScenePlacement(current->frame) != ReviewScenePlacementIssue::None)
            return result(Outcome::Rejected, "Choose an occurrence with an invertible transform.");
          if (found->attachment) {
            // Avoid round-tripping a resolved local pose through a matrix
            // inverse. Even a one-bit difference would discard the redo stack.
            auto resolved = current->target;
            resolved.fallbackWorld = elements(matrix(current->frame) * matrix(found->localTransform));
            if (*found->attachment == resolved) return result(Outcome::Unchanged);
          }
          const auto world = review::placements(document_).at(node.id).world;
          found->attachment = current->target;
          found->attachment->fallbackWorld = elements(world);
          found->localTransform = elements(glm::affineInverse(matrix(current->frame)) * world);
          found->parent.reset();
          break;
        }
        case Operation::Detach:
          if (!found->attachment) return result(Outcome::Unchanged);
          found->localTransform = found->attachment->fallbackWorld;
          found->attachment.reset();
          break;
        case Operation::Update:
          update(*found, std::move(node), document_);
          break;
        case Operation::Duplicate: {
          auto copy = *found;
          selection = copy.id = last = allocateId(last);
          if (copy.name.size() <= 500) copy.name += " copy";
          next.nodes.push_back(std::move(copy));
          break;
        }
        case Operation::Delete: {
          const auto poses = review::placements(document_);
          const auto parent = found->parent;
          const auto inverse = parent ? glm::affineInverse(poses.at(*parent).world) : glm::dmat4(1.0);
          for (auto& child : next.nodes) {
            if (child.parent != node.id) continue;
            child.parent = parent;
            child.localTransform = elements(inverse * poses.at(child.id).world);
          }
          next.nodes.erase(found);
          selection = parent;
          break;
        }
        default: return result(Outcome::Rejected, "Unknown authored object operation.");
      }
      if (previousAssetId && (action == Operation::Update || action == Operation::Delete))
        releaseAsset(next, *previousAssetId);
    }
    validate(next);
    if (next == document_) return result(Outcome::Unchanged);
    const bool changed = authoredChange(next, saved_);
    remember(undo_);
    redo_.clear();
    document_ = std::move(next);
    dirty_ = changed;
    selected_ = selection;
    maxId_ = last;
    revision_ = nextRevision();
    return result(Outcome::Applied);
  } catch (const std::exception& error) {
    return result(Outcome::Rejected, error.what());
  }
}

} // namespace container::util
