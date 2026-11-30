#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/pathtracing/ReferencePathTracePass.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/renderer/temporal/TemporalManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/ReviewProject.h"
#include "Container/utility/SceneManager.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <ranges>
#include <span>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

using scene::SceneGraph;
constexpr auto kNoNode = SceneGraph::kInvalidNode;

struct ExplosionRule {
  uint32_t id;
  uint32_t node;
  uint64_t incarnation;
  glm::dvec3 direction;
  double distance;
};

glm::dvec3 unitDirection(glm::dvec3 direction) {
  const double scale = std::max({std::abs(direction.x), std::abs(direction.y), std::abs(direction.z)});
  if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z) || scale == 0.0)
    throw std::invalid_argument("Enter a finite, nonzero direction.");
  return glm::normalize(direction / scale);
}

std::vector<glm::vec3> buildOffsets(const SceneGraph& graph, std::span<const ExplosionRule> rules, double factor) {
  if (!std::isfinite(factor) || factor < 0.0 || factor > 1.0)
    throw std::invalid_argument("Explosion must be between zero and one.");
  if (factor == 0.0 || rules.empty()) return {};

  std::vector<glm::dvec3> offsets(graph.nodeCount(), glm::dvec3(0.0));
  for (const auto& rule : rules) {
    if (rule.node >= offsets.size() || graph.nodeIncarnation(rule.node) != rule.incarnation)
      throw std::invalid_argument("A rule's occurrence is unavailable.");
    if (rule.distance == 0.0) continue;
    offsets[rule.node] += unitDirection(rule.direction) * (factor * rule.distance);
  }

  std::vector<glm::vec3> result(graph.nodeCount(), glm::vec3(0.0f));
  std::vector<uint32_t> pending(graph.rootNodes());
  while (!pending.empty()) {
    const uint32_t index = pending.back();
    pending.pop_back();
    const auto* node = graph.getNode(index);
    if (!node) continue;
    const auto offset = offsets[index];
    constexpr double floatLimit = std::numeric_limits<float>::max();
    for (glm::length_t axis = 0; axis < 3; ++axis) {
      const double position = double(node->worldTransform[3][axis]) + offset[axis];
      if (!std::isfinite(offset[axis]) || std::abs(offset[axis]) > floatLimit ||
          !std::isfinite(position) || std::abs(position) > floatLimit)
        throw std::invalid_argument("The explosion distance is outside the renderer's coordinate range.");
    }
    result[index] = glm::vec3(offset);
    for (const auto child : node->children) {
      offsets[child] += offset;
      pending.push_back(child);
    }
  }
  return result;
}

uint32_t selectedRuleNode(const SceneGraph& graph, const scene::SceneManager& manager, uint32_t selected) {
  const auto* node = graph.getNode(selected);
  if (!node || node->editorSceneRoot || !graph.isNodeActive(selected) || !graph.isNodeEffectivelySelectable(selected))
    return kNoNode;
  if (node->sourcePrimitiveIndex < 0 || node->meshOwnerGraphNode == kNoNode ||
      !graph.isDescendant(node->meshOwnerGraphNode, selected)) return selected;
  const auto* owner = graph.getNode(node->meshOwnerGraphNode);
  if (!owner || owner->editorSceneRoot || !graph.isNodeEffectivelySelectable(node->meshOwnerGraphNode)) return selected;
  if (node->sourceInstanceIndex >= 0 && owner->sourceNodeIndex >= 0) {
    const auto& source = manager.animationSource();
    if (static_cast<size_t>(owner->sourceNodeIndex) < source.nodes.size()) {
      const auto mesh = source.nodes[owner->sourceNodeIndex].mesh;
      if (mesh >= 0 && static_cast<size_t>(mesh) < source.meshes.size() && source.meshes[mesh].primitives.size() == 1)
        return selected;
    }
  }
  return node->meshOwnerGraphNode;
}

using OccurrenceKey = std::tuple<uint32_t, std::optional<uint32_t>, std::optional<uint32_t>>;

std::optional<OccurrenceKey> occurrenceKey(const SceneGraph& graph, uint32_t index) {
  const auto* node = graph.getNode(index);
  if (!node || node->editorSceneRoot || !graph.isNodeActive(index) || graph.isNodeRetired(index)) return std::nullopt;
  if (node->sourcePrimitiveIndex < 0 && node->sourceInstanceIndex < 0 && node->sourceNodeIndex >= 0)
    return OccurrenceKey{static_cast<uint32_t>(node->sourceNodeIndex), std::nullopt, std::nullopt};
  if (node->sourcePrimitiveIndex < 0 || node->sourceInstanceIndex < 0 ||
      !graph.isDescendant(node->meshOwnerGraphNode, index)) return std::nullopt;
  const auto* owner = graph.getNode(node->meshOwnerGraphNode);
  if (!owner || owner->sourceNodeIndex < 0) return std::nullopt;
  return OccurrenceKey{static_cast<uint32_t>(owner->sourceNodeIndex),
                       static_cast<uint32_t>(node->sourcePrimitiveIndex), static_cast<uint32_t>(node->sourceInstanceIndex)};
}

std::map<OccurrenceKey, uint32_t> sourceNodes(const SceneGraph& graph) {
  std::map<OccurrenceKey, uint32_t> result;
  for (uint32_t index = 0; index < graph.nodeCount(); ++index) {
    if (const auto key = occurrenceKey(graph, index)) {
      const auto [entry, inserted] = result.try_emplace(*key, index);
      if (!inserted) entry->second = kNoNode;
    }
  }
  return result;
}

std::string occurrenceLabel(const SceneGraph& graph, uint32_t index) {
  if (const auto* node = graph.getNode(index); node && !node->name.empty()) return node->name;
  return "Occurrence " + std::to_string(index);
}

} // namespace

struct RendererFrontend::ExplodedAssemblyState {
  std::vector<ExplosionRule> rules;
  std::vector<util::ReviewExplosionView> views;
  std::optional<std::tuple<uint64_t, uint64_t, size_t>> scene;
  uint64_t hierarchyRevision{};
  uint64_t documentGeneration{1};
  uint32_t nextRuleId{1};
  std::optional<uint32_t> focusRuleId;
  double factor{};
  std::string diagnostic;
  bool diagnosticIsError{};

  void resetDraft() {
    rules.clear();
    factor = 0.0;
    nextRuleId = 1;
    focusRuleId.reset();
    diagnostic.clear();
    diagnosticIsError = false;
    ++documentGeneration;
  }
};

bool RendererFrontend::explodedAssemblyActive() const noexcept {
  return subs_.sceneController && subs_.sceneController->hasPresentationOffsets();
}

void RendererFrontend::captureExplodedAssemblyViews(util::ReviewProject& project) const {
  if (explodedAssembly_) project.explosionViews = explodedAssembly_->views;
}

void RendererFrontend::restoreExplodedAssemblyViews(const util::ReviewProject& project) {
  if (!explodedAssembly_ && project.explosionViews.empty()) return;
  if (!explodedAssembly_) explodedAssembly_ = std::make_shared<ExplodedAssemblyState>();
  explodedAssembly_->resetDraft();
  explodedAssembly_->scene.reset();
  explodedAssembly_->views = project.explosionViews;
  if (subs_.sceneController) subs_.sceneController->setPresentationOffsets({});
}

void RendererFrontend::processExplodedAssemblyUi() {
  if (!subs_.guiManager || !subs_.sceneManager || !subs_.sceneController) return;
  auto& gui = *subs_.guiManager;
  const auto request = gui.consumeExplodedAssemblyRequest();
  if (!explodedAssembly_ && !gui.explodedAssemblyVisible() && !request) return;
  if (!explodedAssembly_) explodedAssembly_ = std::make_shared<ExplodedAssemblyState>();
  auto& state = *explodedAssembly_;
  const auto& manager = std::as_const(*subs_.sceneManager);
  const auto selected = selectedRuleNode(sceneGraph_, manager, sceneState_.selectedMeshNode);
  const auto context = std::tuple{sceneGraph_.identity(), manager.materialAssetIdentity(), manager.selectedScene()};

  const auto publish = [&](double factor, std::span<const ExplosionRule> rules) {
    if (!subs_.sceneController->setPresentationOffsets(buildOffsets(sceneGraph_, rules, factor))) return;
    clearMeasurementCandidate();
    cancelMeasurementRegion();
    interactionController_.stopMeasurementRegionGesture();
    selectionNavigationAnchor_ = {};
    refreshSceneObjectData();
    syncSceneProviders();
    if (subs_.temporalManager) subs_.temporalManager->reset("exploded assembly changed");
    if (subs_.referencePathTracePass) subs_.referencePathTracePass->invalidateHistory();
  };

  if (state.scene != context) {
    state.resetDraft();
    state.scene = context;
    state.hierarchyRevision = sceneGraph_.hierarchyRevision();
    publish(0.0, {});
  } else if (state.hierarchyRevision != sceneGraph_.hierarchyRevision()) {
    state.hierarchyRevision = sceneGraph_.hierarchyRevision();
    std::erase_if(state.rules, [&](const auto& rule) {
      return sceneGraph_.nodeIncarnation(rule.node) != rule.incarnation || !sceneGraph_.isNodeActive(rule.node) ||
             sceneGraph_.isNodeRetired(rule.node);
    });
    try {
      publish(state.factor, state.rules);
    } catch (const std::invalid_argument& error) {
      publish(0.0, {});
      state.factor = 0.0;
      state.diagnostic = error.what();
      state.diagnosticIsError = true;
    }
  }

  using Command = ui::ExplodedAssemblyCommand;
  if (request && request->documentGeneration == state.documentGeneration && !modelLoadPending()) {
    state.diagnostic.clear();
    state.diagnosticIsError = false;
    try {
      const auto importedScene = static_cast<uint32_t>(manager.selectedScene());
      const auto view = std::ranges::find(state.views, request->viewName, &util::ReviewExplosionView::name);
      switch (request->command) {
        case Command::SetFactor:
          publish(request->factor, state.rules);
          state.factor = request->factor;
          break;
        case Command::AddSelection: {
          if (selected == kNoNode) throw std::invalid_argument("Select an occurrence in the glTF assembly.");
          if (const auto existing = std::ranges::find(state.rules, selected, &ExplosionRule::node);
              existing != state.rules.end()) {
            state.focusRuleId = existing->id;
            break;
          }
          if (state.rules.size() >= util::kMaxReviewExplosionRulesPerView || state.nextRuleId == UINT32_MAX)
            throw std::invalid_argument("This explosion has reached its rule limit.");
          const auto& node = *sceneGraph_.getNode(selected);
          const auto* parent = sceneGraph_.getNode(node.parent);
          const glm::dvec3 radial = glm::dvec3(node.worldTransform[3]) -
              (parent ? glm::dvec3(parent->worldTransform[3]) : glm::dvec3(0.0));
          const auto direction = glm::dot(radial, radial) > 1.0e-12 ? unitDirection(radial) : glm::dvec3(1, 0, 0);
          const auto bounds = subs_.sceneController->nodeWorldBounds(selected);
          const double distance = bounds.valid ? std::max(0.001, 0.5 * bounds.radius) : 1.0;
          auto rules = state.rules;
          rules.push_back({state.nextRuleId, selected, sceneGraph_.nodeIncarnation(selected), direction, distance});
          publish(state.factor, rules);
          state.rules = std::move(rules);
          state.focusRuleId = state.nextRuleId++;
          break;
        }
        case Command::UpdateRule:
        case Command::RemoveRule: {
          auto rules = state.rules;
          const auto rule = std::ranges::find(rules, request->ruleId, &ExplosionRule::id);
          if (rule == rules.end()) throw std::invalid_argument("This explosion rule is no longer available.");
          if (request->command == Command::RemoveRule) {
            rules.erase(rule);
          } else {
            if (!std::isfinite(request->distance) || request->distance < 0.0 ||
                request->distance > std::numeric_limits<float>::max())
              throw std::invalid_argument("Enter a finite, nonnegative distance in renderer units.");
            rule->direction = unitDirection(request->worldDirection);
            rule->distance = request->distance;
          }
          publish(state.factor, rules);
          state.rules = std::move(rules);
          break;
        }
        case Command::SaveView: {
          const auto& name = request->viewName;
          if (name.size() > util::kMaxReviewExplosionViewNameBytes || name.find_first_not_of(' ') == std::string::npos ||
              std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; }))
            throw std::invalid_argument("Enter a name without control characters.");
          if (view != state.views.end() && !request->replaceExisting)
            throw std::invalid_argument("A view with that name already exists.");
          if (state.rules.empty()) throw std::invalid_argument("Add at least one occurrence rule before saving a view.");
          if (view == state.views.end() && state.views.size() >= util::kMaxReviewExplosionViews)
            throw std::invalid_argument("The project has reached its exploded-view limit.");
          size_t rulesInProject = state.rules.size();
          for (const auto& saved : state.views)
            if (saved.name != name) rulesInProject += saved.rules.size();
          if (rulesInProject > util::kMaxReviewExplosionRules)
            throw std::invalid_argument("The project has reached its explosion rule limit.");
          auto source = reviewMeasurementSourceIdentity(false);
          if (!source) throw std::invalid_argument("Open a source glTF or GLB with stable occurrence IDs before saving a view.");
          source->gltfScene = importedScene;
          const auto nodes = sourceNodes(sceneGraph_);
          util::ReviewExplosionView saved{.name = name, .amount = state.factor};
          saved.rules.reserve(state.rules.size());
          for (const auto& rule : state.rules) {
            const auto key = occurrenceKey(sceneGraph_, rule.node);
            if (!key || !nodes.contains(*key) || nodes.at(*key) != rule.node)
              throw std::invalid_argument("All rules must identify distinct occurrences in the saved glTF source.");
            auto object = *source;
            std::tie(object.gltfSourceNode, object.gltfPrimitive, object.gltfInstance) = *key;
            saved.rules.push_back({std::move(object), {rule.direction.x, rule.direction.y, rule.direction.z}, rule.distance});
          }
          if (view == state.views.end()) state.views.push_back(std::move(saved));
          else *view = std::move(saved);
          state.diagnostic = "Named view saved. Use Save Project to keep it.";
          break;
        }
        case Command::LoadView: {
          if (view == state.views.end()) throw std::invalid_argument("This named view is no longer available.");
          const auto source = reviewMeasurementSourceIdentity(false);
          const auto nodes = sourceNodes(sceneGraph_);
          std::vector<ExplosionRule> rules;
          rules.reserve(view->rules.size());
          for (const auto& item : view->rules) {
            const auto& object = item.occurrence;
            if (!source || object.sourceKey != source->sourceKey || object.fingerprint != source->fingerprint ||
                !object.gltfSourceNode || object.gltfScene != importedScene)
              throw std::invalid_argument("This view references a missing, changed, or inactive glTF source.");
            const auto match = nodes.find({*object.gltfSourceNode, object.gltfPrimitive, object.gltfInstance});
            if (match == nodes.end() || match->second == kNoNode)
              throw std::invalid_argument("An occurrence in this view is missing or ambiguous.");
            const auto node = match->second;
            rules.push_back({static_cast<uint32_t>(rules.size() + 1), node, sceneGraph_.nodeIncarnation(node),
                             {item.direction[0], item.direction[1], item.direction[2]}, item.distance});
          }
          publish(view->amount, rules);
          state.resetDraft();
          state.factor = view->amount;
          state.rules = std::move(rules);
          state.nextRuleId = static_cast<uint32_t>(state.rules.size()) + 1;
          break;
        }
        case Command::DeleteView:
          if (view == state.views.end()) throw std::invalid_argument("This named view is no longer available.");
          state.views.erase(view);
          state.diagnostic = "Named view removed. Use Save Project to keep the change.";
          break;
      }
    } catch (const std::exception& error) {
      state.diagnostic = error.what();
      state.diagnosticIsError = true;
    }
  }

  ui::ExplodedAssemblyUiState view;
  view.documentGeneration = state.documentGeneration;
  view.factor = state.factor;
  view.isExploded = explodedAssemblyActive();
  view.busy = modelLoadPending();
  view.canAddSelection = selected != kNoNode;
  if (view.canAddSelection) view.selectionLabel = occurrenceLabel(sceneGraph_, selected);
  else view.selectionDiagnostic = "Select an occurrence in a glTF assembly.";
  view.focusRuleId = std::exchange(state.focusRuleId, std::nullopt);
  view.diagnostic = state.diagnostic;
  view.diagnosticIsError = state.diagnosticIsError;
  for (const auto& rule : state.rules)
    view.rules.push_back({rule.id, occurrenceLabel(sceneGraph_, rule.node), rule.direction, rule.distance});
  for (const auto& saved : state.views) view.viewNames.push_back(saved.name);
  gui.setExplodedAssemblyUiState(std::move(view));
}

} // namespace container::renderer
