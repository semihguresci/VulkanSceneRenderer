#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/scene/AssemblyPartsList.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"
#include "Container/utility/SceneManager.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace container::renderer {
namespace {

constexpr auto kNoNode = scene::SceneGraph::kInvalidNode;

bool unresolved(const AssemblyPartRow& row) { return row.identity == AssemblyPartIdentity::Unresolved; }

std::string branchScope(const AssemblyPartBranch& branch) { return std::to_string(branch.graphNode); }

ui::AssemblyPartsRowUi makeRow(const AssemblyPartRow& row, size_t total, size_t visible, bool stale) {
  return {.key = row.key, .name = row.name, .partId = row.partId,
          .itemNumber = stale ? std::nullopt : std::optional{row.itemNumber},
          .total = static_cast<uint32_t>(total), .visible = static_cast<uint32_t>(visible),
          .unresolved = unresolved(row) ? static_cast<uint32_t>(total) : 0u};
}

std::optional<size_t> findBranch(const AssemblyPartsList& parts, const std::optional<std::string>& scope) {
  if (!scope) return std::nullopt;
  const auto branch = std::ranges::find_if(parts.branches, [&](const auto& candidate) {
    return branchScope(candidate) == *scope;
  });
  return branch == parts.branches.end() ? std::nullopt : std::optional{static_cast<size_t>(branch - parts.branches.begin())};
}

const AssemblyPartRow* selectedPart(const AssemblyPartsList& parts, uint32_t selected) {
  const auto row = parts.rowByGraphNode.find(selected);
  return row == parts.rowByGraphNode.end() ? nullptr : &parts.rows[row->second];
}

bool partIdValid(std::string_view id) {
  return id.size() <= util::kMaxReviewAssemblyPartIdBytes && id.find_first_not_of(' ') != std::string::npos &&
      std::ranges::none_of(id, [](unsigned char c) { return c < 32 || c == 127; });
}

void appendHierarchy(const AssemblyPartsList& parts, ui::AssemblyPartsUiState& view) {
  struct BranchDepth { size_t index; uint32_t depth; };
  std::vector<BranchDepth> pending;
  for (auto branch = parts.rootBranches.rbegin(); branch != parts.rootBranches.rend(); ++branch)
    pending.push_back({*branch, 0});
  std::vector<BranchDepth> order;
  order.reserve(parts.branches.size());
  while (!pending.empty()) {
    const auto current = pending.back();
    pending.pop_back();
    order.push_back(current);
    for (auto child = parts.branches[current.index].children.rbegin(); child != parts.branches[current.index].children.rend(); ++child)
      pending.push_back({*child, current.depth + 1});
  }
  std::vector<uint32_t> unresolvedTotals(parts.branches.size());
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const auto& branch = parts.branches[it->index];
    auto& count = unresolvedTotals[it->index];
    for (const auto child : branch.children) count += unresolvedTotals[child];
    for (const auto& bucket : branch.parts)
      if (unresolved(parts.rows[bucket.row])) count += static_cast<uint32_t>(bucket.occurrences.size());
  }
  for (const auto [index, depth] : order) {
    const auto& branch = parts.branches[index];
    const auto scope = branchScope(branch);
    view.hierarchyRows.push_back({.row = {.name = branch.name, .total = static_cast<uint32_t>(branch.totalCount),
          .visible = static_cast<uint32_t>(branch.visibleCount), .unresolved = unresolvedTotals[index]},
          .branchScope = scope, .depth = depth, .branch = true});
    for (const auto& bucket : branch.parts)
      view.hierarchyRows.push_back({.row = makeRow(parts.rows[bucket.row], bucket.occurrences.size(),
          bucket.visibleCount, view.numberingNeedsRestart), .branchScope = scope, .depth = depth + 1});
  }
}

} // namespace

struct RendererFrontend::AssemblyPartsState {
  std::vector<util::ReviewAssemblyParts> saved;
  AssemblyPartsList catalog;
  std::optional<std::tuple<uint64_t, uint64_t, size_t>> scene;
  std::optional<util::ReviewProjectSelection> liveSource;
  std::optional<size_t> scope;
  uint64_t generation{1};
  uint64_t graphRevision{};
  uint64_t hierarchyRevision{};
  uint32_t selectedNode{kNoNode};
  bool viewportSelected{true};
  bool rebuild{true};
  bool numberingNeedsRestart{};
  bool showCallouts{};
  bool diagnosticIsError{};
  std::string diagnostic;
  std::string row;
  std::optional<std::string> branch;
};

void RendererFrontend::captureAssemblyPartsReview(util::ReviewProject& project) const {
  if (assemblyParts_) project.assemblyParts = assemblyParts_->saved;
}

void RendererFrontend::restoreAssemblyPartsReview(const util::ReviewProject& project) {
  if (!assemblyParts_ && project.assemblyParts.empty()) return;
  const auto generation = assemblyParts_ ? assemblyParts_->generation + 1 : 1;
  assemblyParts_ = std::make_shared<AssemblyPartsState>();
  assemblyParts_->generation = generation;
  assemblyParts_->saved = project.assemblyParts;
}

void RendererFrontend::assemblyPartsViewportSelectionChanged() noexcept {
  if (assemblyParts_) assemblyParts_->viewportSelected = true;
}

void RendererFrontend::processAssemblyPartsUi() {
  if (!subs_.guiManager || !subs_.sceneManager) return;
  auto& gui = *subs_.guiManager;
  const auto request = gui.consumeAssemblyPartsRequest();
  if (!assemblyParts_ && !gui.assemblyPartsVisible() && !request) return;
  if (!assemblyParts_) assemblyParts_ = std::make_shared<AssemblyPartsState>();
  auto& state = *assemblyParts_;
  const auto& manager = std::as_const(*subs_.sceneManager);
  const bool hasSource = !manager.isDefaultTestSceneActive() && !manager.animationSource().meshes.empty();
  const auto context = std::tuple{sceneGraph_.identity(), manager.materialAssetIdentity(), manager.selectedScene()};
  const auto activeScene = static_cast<uint32_t>(manager.selectedScene());

  if (state.scene != context) {
    state.scene = context;
    state.liveSource = hasSource ? reviewMeasurementSourceIdentity(false) : std::nullopt;
    if (hasSource && !state.liveSource && std::ranges::count(state.saved, activeScene, &util::ReviewAssemblyParts::scene) == 1) {
      // A project can retain an unavailable old source while the user opens
      // a newer glTF directly. Use its loaded fingerprint only to offer an
      // explicit numbering restart, without applying the old mappings.
      const auto saved = std::ranges::find(state.saved, activeScene, &util::ReviewAssemblyParts::scene);
      try {
        const auto source = captureReviewProjectSource(false);
        const auto revision = util::ReviewProjectSourceRevision(source);
        if (revision != saved->revision)
          state.liveSource = util::ReviewProjectSelection{.sourceKey = saved->sourceKey, .fingerprint = revision};
      } catch (const std::exception&) {
        // The loaded scene does not have a portable source inventory.
      }
    }
    state.scope.reset();
    state.numberingNeedsRestart = false;
    state.showCallouts = false;
    state.catalog = {};
    state.row.clear();
    state.branch.reset();
    state.diagnostic.clear();
    state.diagnosticIsError = false;
    state.viewportSelected = true;
    state.rebuild = true;
    state.hierarchyRevision = sceneGraph_.hierarchyRevision();
    ++state.generation;
    if (!hasSource && !state.saved.empty()) state.numberingNeedsRestart = true;
    if (hasSource) {
      const auto scope = std::ranges::find_if(state.saved, [&](const auto& saved) {
        return saved.scene == activeScene && (!state.liveSource || saved.sourceKey == state.liveSource->sourceKey);
      });
      if (scope != state.saved.end()) {
        state.scope = static_cast<size_t>(scope - state.saved.begin());
        state.numberingNeedsRestart = !state.liveSource || state.liveSource->fingerprint != scope->revision;
        state.showCallouts = scope->calloutsVisible && !state.numberingNeedsRestart;
      }
    }
  } else if (state.hierarchyRevision != sceneGraph_.hierarchyRevision()) {
    state.hierarchyRevision = sceneGraph_.hierarchyRevision();
    state.branch.reset();
    ++state.generation;
  }

  const auto buildCatalog = [&](bool establishScope) {
    if (!hasSource) {
      state.catalog = {};
      return;
    }
    AssemblyPartMappings mappings;
    AssemblyPartItemNumbers numbers;
    if (state.scope && !state.numberingNeedsRestart) {
      const auto& saved = state.saved[*state.scope];
      for (const auto& mapping : saved.mappings) mappings.emplace(mapping.mesh, mapping.partId);
      for (const auto& item : saved.itemNumbers) numbers.emplace(item.key, item.itemNumber);
    } else if (!state.numberingNeedsRestart) {
      numbers = state.catalog.itemNumbers;
    }
    auto catalog = BuildAssemblyPartsList(sceneGraph_, manager.animationSource(), mappings, numbers);
    const bool newScope = establishScope && !state.scope && state.liveSource && !catalog.rows.empty();
    if (newScope && state.saved.size() >= util::kMaxReviewAssemblyPartsScopes)
      throw std::invalid_argument("The project has reached its parts-list limit.");
    if (newScope || (state.scope && !state.numberingNeedsRestart)) {
      size_t count = catalog.itemNumbers.size();
      for (size_t index = 0; index < state.saved.size(); ++index)
        if (!state.scope || index != *state.scope) count += state.saved[index].itemNumbers.size();
      if (count > util::kMaxReviewAssemblyItemNumbers)
        throw std::invalid_argument("The project has reached its assembly item-number limit.");
      if (newScope || catalog.itemNumbers != numbers) {
        std::vector<util::ReviewAssemblyItemNumber> items;
        items.reserve(catalog.itemNumbers.size());
        for (const auto& [key, itemNumber] : catalog.itemNumbers) items.push_back({key, itemNumber});
        if (newScope) {
          state.saved.push_back({.sourceKey = state.liveSource->sourceKey, .revision = state.liveSource->fingerprint,
                                .scene = activeScene, .calloutsVisible = state.showCallouts,
                                .itemNumbers = std::move(items)});
          state.scope = state.saved.size() - 1;
        } else {
          state.saved[*state.scope].itemNumbers = std::move(items);
        }
      }
    }
    state.catalog = std::move(catalog);
  };

  if ((state.rebuild || state.graphRevision != sceneGraph_.revision()) &&
      (gui.assemblyPartsVisible() || state.showCallouts || request)) {
    state.graphRevision = sceneGraph_.revision();
    state.rebuild = false;
    try {
      buildCatalog(gui.assemblyPartsVisible());
    } catch (const std::exception& error) {
      state.catalog = {};
      state.diagnostic = error.what();
      state.diagnosticIsError = true;
    }
  }

  const auto currentNode = sceneState_.selectedMeshNode;
  const auto* occurrenceRow = selectedPart(state.catalog, currentNode);
  if (std::exchange(state.viewportSelected, false) || state.selectedNode != currentNode) {
    state.selectedNode = currentNode;
    state.row = occurrenceRow ? occurrenceRow->key : std::string{};
    state.branch.reset();
  }
  const bool canMap = occurrenceRow && unresolved(*occurrenceRow) && state.scope && !state.numberingNeedsRestart;

  using Command = ui::AssemblyPartsCommand;
  if (request && request->documentGeneration == state.generation && !modelLoadPending()) {
    state.diagnostic.clear();
    state.diagnosticIsError = false;
    try {
      switch (request->command) {
        case Command::SelectRow: {
          if (request->branchScope && !findBranch(state.catalog, request->branchScope))
            throw std::invalid_argument("That assembly branch is no longer available.");
          if (!request->rowKey.empty() && !std::ranges::contains(state.catalog.rows, request->rowKey, &AssemblyPartRow::key))
            throw std::invalid_argument("That assembly part is no longer available.");
          state.row = request->rowKey;
          state.branch = request->branchScope;
          break;
        }
        case Command::MapSelected: {
          if (!canMap) throw std::invalid_argument("Select an unresolved mesh in a verified glTF source.");
          if (!partIdValid(request->partId)) throw std::invalid_argument("Enter a valid part ID.");
          const auto mesh = occurrenceRow->occurrences.front().sourceMesh;
          auto& mappings = state.saved[*state.scope].mappings;
          auto previous = mappings;
          size_t total = 0;
          for (const auto& saved : state.saved) total += saved.mappings.size();
          const auto mapping = std::ranges::find(mappings, mesh, &util::ReviewAssemblyPartMapping::mesh);
          if (mapping == mappings.end()) {
            if (total >= util::kMaxReviewAssemblyPartMappings)
              throw std::invalid_argument("The project has reached its part mapping limit.");
            mappings.push_back({mesh, request->partId});
          } else {
            mapping->partId = request->partId;
          }
          try {
            buildCatalog(true);
          } catch (...) {
            mappings = std::move(previous);
            throw;
          }
          const auto* mapped = selectedPart(state.catalog, currentNode);
          state.row = mapped ? mapped->key : std::string{};
          state.branch.reset();
          state.diagnostic = "Part ID assigned. Use Save Project to keep the mapping.";
          break;
        }
        case Command::RestartNumbering: {
          if (!state.scope || !state.liveSource || !state.numberingNeedsRestart)
            throw std::invalid_argument("Open a verified source before restarting the parts list.");
          auto& saved = state.saved[*state.scope];
          auto previous = saved;
          saved = {.sourceKey = state.liveSource->sourceKey, .revision = state.liveSource->fingerprint,
                   .scene = activeScene};
          state.numberingNeedsRestart = false;
          try {
            buildCatalog(true);
          } catch (...) {
            saved = std::move(previous);
            state.numberingNeedsRestart = true;
            throw;
          }
          ++state.generation;
          state.diagnostic = "Started a new parts list for the current source revision.";
          break;
        }
        case Command::ExportCsv: {
          if (state.numberingNeedsRestart || state.catalog.rows.empty())
            throw std::invalid_argument("Resolve the active parts list before exporting it.");
          if (request->path.empty()) throw std::invalid_argument("Choose an assembly CSV destination.");
          auto output = std::filesystem::absolute(util::pathFromUtf8(request->path)).lexically_normal();
          if (output.extension().empty()) output += ".csv";
          auto extension = util::pathToUtf8(output.extension());
          std::ranges::transform(extension, extension.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
          });
          if (extension != ".csv") throw std::invalid_argument("Choose a .csv destination.");
          validateAssemblyPartsExportPath(output);
          util::writeFileAtomically(output, AssemblyPartsListCsv(state.catalog), request->replaceExisting ?
              util::AtomicFilePublication::ReplaceExisting : util::AtomicFilePublication::CreateNew);
          state.diagnostic = "Exported the assembly parts list.";
          gui.setStatusMessage(state.diagnostic);
          break;
        }
        case Command::SetCallouts:
          state.showCallouts = request->showCallouts && !state.numberingNeedsRestart;
          if (state.scope && !state.numberingNeedsRestart) state.saved[*state.scope].calloutsVisible = state.showCallouts;
          break;
      }
    } catch (const std::exception& error) {
      state.diagnostic = error.what();
      state.diagnosticIsError = true;
    }
  }

  ui::AssemblyPartsUiState view;
  view.documentGeneration = state.generation;
  view.busy = modelLoadPending();
  view.selectedRowKey = state.row;
  view.selectedBranchScope = state.branch;
  view.numberingNeedsRestart = state.numberingNeedsRestart;
  view.canExport = !state.catalog.rows.empty() && !state.numberingNeedsRestart;
  view.showCallouts = state.showCallouts;
  view.diagnostic = state.diagnostic;
  view.diagnosticIsError = state.diagnosticIsError;
  const auto* part = selectedPart(state.catalog, currentNode);
  if (part) {
    view.selectedOccurrenceLabel = part->name;
    view.canMapSelected = unresolved(*part) && state.scope && !state.numberingNeedsRestart;
    if (unresolved(*part) && !view.canMapSelected && !state.numberingNeedsRestart)
      view.selectionDiagnostic = "Open a verified glTF source to save a mesh-to-part mapping.";
  } else {
    view.selectionDiagnostic = "Select an occurrence to see its part row.";
  }
  if (view.diagnostic.empty() && state.numberingNeedsRestart) {
    view.diagnostic = state.liveSource ? "The saved list belongs to another source revision. Review it before restarting numbering." :
                                        "The saved parts list needs a verified glTF source before numbers can be used.";
  }
  if (gui.assemblyPartsVisible()) {
    view.flatRows.reserve(state.catalog.rows.size());
    for (const auto& row : state.catalog.rows)
      view.flatRows.push_back(makeRow(row, row.occurrences.size(), row.visibleCount, state.numberingNeedsRestart));
    appendHierarchy(state.catalog, view);
  }
  gui.setAssemblyPartsUiState(std::move(view));
}

void RendererFrontend::drawAssemblyPartsOverlay(const ui::GuiPanelBounds& viewport, const glm::dmat4& viewProjection) const {
  if (!assemblyParts_ || !subs_.guiManager || !subs_.sceneController) return;
  const auto& state = *assemblyParts_;
  const auto& catalog = state.catalog;
  const bool highlight = subs_.guiManager->assemblyPartsVisible() && (!state.row.empty() || state.branch);
  const bool callouts = state.showCallouts && !state.numberingNeedsRestart;
  if (!highlight && !callouts) return;

  std::unordered_set<const AssemblyPartOccurrence*> selected;
  if (highlight) {
    if (const auto branch = findBranch(catalog, state.branch)) {
      std::vector<size_t> pending{*branch};
      while (!pending.empty()) {
        const auto index = pending.back();
        pending.pop_back();
        const auto& entry = catalog.branches[index];
        for (const auto& bucket : entry.parts) {
          const auto& row = catalog.rows[bucket.row];
          if (state.row.empty() || row.key == state.row)
            for (const auto item : bucket.occurrences) selected.insert(&row.occurrences[item]);
        }
        if (state.row.empty()) pending.insert(pending.end(), entry.children.begin(), entry.children.end());
      }
    } else if (!state.row.empty()) {
      const auto row = std::ranges::find(catalog.rows, state.row, &AssemblyPartRow::key);
      if (row != catalog.rows.end())
        for (const auto& occurrence : row->occurrences) selected.insert(&occurrence);
    }
  }

  std::vector<ui::AssemblyPartsOverlayOccurrence> bounds;
  std::unordered_map<uint32_t, size_t> drawable;
  constexpr double infinity = std::numeric_limits<double>::infinity();
  for (const auto& row : catalog.rows) {
    for (const auto& occurrence : row.occurrences) {
      const bool highlighted = selected.contains(&occurrence);
      if (!occurrence.visible || (!highlighted && !callouts)) continue;
      const auto index = bounds.size();
      bounds.push_back({callouts ? std::optional{row.itemNumber} : std::nullopt,
                        glm::dvec3(infinity), glm::dvec3(-infinity), highlighted});
      drawable.try_emplace(occurrence.graphNode, index);
      for (const auto node : occurrence.drawNodes) drawable.try_emplace(node, index);
    }
  }

  const auto& controller = *subs_.sceneController;
  const auto& objects = controller.rasterObjectData();
  for (uint32_t index = 0; index < objects.size(); ++index) {
    const auto draw = drawable.find(controller.nodeIndexForObject(index));
    if (draw == drawable.end()) continue;
    const auto sphere = objects[index].boundingSphere;
    const glm::dvec3 center(sphere);
    const double radius = std::max(double(sphere.w), 0.0);
    if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z) || !std::isfinite(radius)) continue;
    auto& boundsForOccurrence = bounds[draw->second];
    boundsForOccurrence.worldBoundsMin = glm::min(boundsForOccurrence.worldBoundsMin, center - radius);
    boundsForOccurrence.worldBoundsMax = glm::max(boundsForOccurrence.worldBoundsMax, center + radius);
  }
  std::erase_if(bounds, [](const auto& entry) { return !std::isfinite(entry.worldBoundsMin.x); });
  subs_.guiManager->drawAssemblyPartsOverlay(viewport, viewProjection, bounds);
}

} // namespace container::renderer
