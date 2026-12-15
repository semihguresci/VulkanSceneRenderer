#include "Container/renderer/core/RendererFrontend.h"

#include "BimAnalysisState.h"
#include "Container/renderer/bim/BimClearance.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/renderer/temporal/TemporalCapture.h"
#include "Container/utility/BcfViewpoint.h"
#include "Container/utility/BcfCoordination.h"
#include "Container/geometry/IfcFederation.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <stdexcept>
#include <unordered_map>

namespace container::renderer {
namespace {

std::string bimElementId(const BimElementMetadataView& element) {
  if (isFederatedBimSourceId(element.sourceId)) return std::string(element.sourceId);
  if (!element.guid.empty()) return std::string(element.guid);
  if (!element.sourceId.empty()) return std::string(element.sourceId);
  return "Object " + std::to_string(element.objectIndex);
}

double cubicMetres(const BimManager& model, double volume) {
  // The loader already converted the source length units. Undo the optional
  // display scale, keeping native element transforms in the measured volume.
  const auto& units = model.modelUnitMetadata();
  const double scale = units.hasImportScale ? units.importScale : 1.0;
  return volume / (scale * scale * scale);
}

const char* clearanceRelationLabel(BimClearanceRelation relation) {
  switch (relation) {
    case BimClearanceRelation::Gap: return "Gap";
    case BimClearanceRelation::Contact: return "Contact";
    case BimClearanceRelation::Penetration: return "Penetration";
  }
  return "Gap";
}

using ClashGroupMembers = std::vector<container::ui::BimHardClashElementRef>;

std::vector<uint8_t> clashMembership(const BimManager& model,
                                    const container::ui::BimHardClashRunRequest& request) {
  std::vector<uint8_t> membership(model.objectData().size());
  const auto addGroup = [&](const container::ui::BimHardClashGroup& group, uint8_t bit) {
    if (const auto* category = std::get_if<std::string>(&group.members)) {
      for (const auto& element : model.elementMetadata()) {
        if (element.type == *category) membership.at(element.objectIndex) |= bit;
      }
      return;
    }
    for (const auto& ref : std::get<ClashGroupMembers>(group.members)) {
      if (!ref.guid.empty() || !ref.sourceId.empty()) {
        const bool scoped = isFederatedBimSourceId(ref.sourceId);
        const auto objects = scoped || ref.guid.empty() ? model.objectIndicesForSourceId(ref.sourceId)
                                                        : model.objectIndicesForGuid(ref.guid);
        for (const auto object : objects) {
          if ((scoped || request.minimumClearanceMeters) && !ref.guid.empty() && !ref.sourceId.empty()) {
            const auto element = model.metadataForObject(object);
            if (!element || element->sourceId != ref.sourceId || element->guid != ref.guid) continue;
          }
          membership.at(object) |= bit;
        }
      } else if (model.metadataForObject(ref.objectIndex)) {
        membership.at(ref.objectIndex) |= bit;
      }
    }
  };
  addGroup(request.first, kBimHardClashGroupA);
  addGroup(request.second, kBimHardClashGroupB);
  return membership;
}

std::vector<BimHardClashElement> snapshotClashElements(
    const BimManager& model, const container::ui::BimHardClashRunRequest& request) {
  const BimHardClashLimits limits;
  const auto membership = clashMembership(model, request);
  constexpr size_t unused = std::numeric_limits<size_t>::max();
  std::vector<size_t> objectToElement(membership.size(), unused);
  std::vector<BimHardClashElement> elements;
  std::map<std::pair<uint64_t, std::string_view>, size_t> byProduct;
  const auto productKey = [&](const BimElementMetadataView& element) {
    const uint64_t id = element.productIdentityId ? element.productIdentityId : (uint64_t{1} << 32) + element.objectIndex;
    return std::pair{id, request.minimumClearanceMeters ? element.sourceId : std::string_view{}};
  };
  for (const auto& element : model.elementMetadata()) {
    const auto index = element.objectIndex;
    const auto groups = membership[index];
    if (!groups) continue;
    const auto entry = byProduct.try_emplace(productKey(element), elements.size());
    if (entry.second) {
      if (elements.size() == limits.maxElements)
        throw std::runtime_error("Select fewer elements to fit the clash check memory limit");
      elements.push_back({.objectIndex = index});
    }
    elements[entry.first->second].groups |= groups;
  }
  for (const auto& element : model.elementMetadata()) {
    if (element.geometryKind != BimGeometryKind::Mesh) continue;
    const auto product = byProduct.find(productKey(element));
    if (product != byProduct.end()) objectToElement[element.objectIndex] = product->second;
  }

  const auto vertices = model.vertices();
  const auto indices = model.indices();
  size_t totalTriangles = 0;
  const auto append = [&](const DrawCommand& draw, uint32_t objectIndex) {
    const auto destination = objectToElement.at(objectIndex);
    if (destination == unused) return;
    auto& element = elements[destination];
    if (!element.unavailableReason.empty()) return;
    const auto first = size_t(draw.firstIndex);
    const auto count = size_t(draw.indexCount);
    if (first > indices.size() || count > indices.size() - first || count % 3) {
      element.unavailableReason = "Invalid triangle index range";
      return;
    }
    if (count / 3 > limits.maxTrianglesPerElement - element.triangles.size()) {
      element.unavailableReason = "Element exceeds the clash mesh size limit";
      return;
    }
    if (count / 3 > limits.maxTriangles - totalTriangles)
      throw std::runtime_error("Select fewer elements to fit the clash geometry memory limit");
    const glm::dmat4 world(model.objectData()[objectIndex].model);
    const bool reflected = glm::determinant(glm::dmat3(world)) < 0.0;
    std::unordered_map<uint32_t, uint32_t> localIndices;
    for (size_t offset = first; offset < first + count; offset += 3) {
      std::array<uint32_t, 3> triangle{};
      for (size_t corner = 0; corner < triangle.size(); ++corner) {
        const auto vertex = indices[offset + corner];
        if (vertex >= vertices.size()) {
          element.unavailableReason = "Triangle references a missing vertex";
          return;
        }
        const auto mapped = localIndices.try_emplace(vertex, static_cast<uint32_t>(element.vertices.size()));
        if (mapped.second) {
          if (element.vertices.size() == limits.maxVerticesPerElement) {
            element.unavailableReason = "Element exceeds the clash mesh size limit";
            return;
          }
          element.vertices.emplace_back(world * glm::dvec4(vertices[vertex].position, 1.0));
        }
        triangle[corner] = mapped.first->second;
      }
      if (reflected) std::swap(triangle[1], triangle[2]);
      element.triangles.push_back(triangle);
      ++totalTriangles;
    }
  };
  // The unfiltered mesh draws retain one geometry range per instance. A BIM
  // product can have several draw rows with different materials or matrices.
  for (const auto* draws : {&model.opaqueDrawCommands(), &model.transparentDrawCommands()}) {
    for (const auto& draw : *draws) {
      for (uint32_t instance = 0; instance < draw.instanceCount; ++instance)
        append(draw, draw.objectIndex + instance);
    }
  }
  for (auto& element : elements) {
    if (element.triangles.empty() && element.unavailableReason.empty())
      element.unavailableReason = request.minimumClearanceMeters ? "Element has no surface triangles"
                                                                : "Element has no solid triangle geometry";
  }
  return elements;
}

}  // namespace

bool RendererFrontend::bimClashMatchesScene() const {
  return bimClash_.matches(bimAnalysisRevision(subs_.bimManager.get()));
}

void RendererFrontend::startBimClash(const container::ui::BimHardClashRunRequest& request,
                                     std::optional<double> toleranceMeters) {
  pollBimClash();
  if (!bimClash_.busy()) coordinationRunId_.clear();
  const auto revision = bimAnalysisRevision(subs_.bimManager.get());
  if (!revision) {
    pollBimClash();
    throw std::runtime_error("Open a BIM model before checking for clashes");
  }
  const auto& model = *subs_.bimManager;
  bimClash_.start(*revision, BimClashCheck{request.minimumClearanceMeters},
      [&](BimClashCheck& check) {
        std::optional<double> thresholdWorld;
        double toleranceWorld = 0.0;
        if (const auto threshold = request.minimumClearanceMeters) {
          if (!std::isfinite(*threshold) || *threshold <= 0.0)
            throw std::runtime_error("Enter a positive finite minimum clearance.");
          const auto scale = model.modelMetersPerRendererUnit();
          if (!scale || !std::isfinite(*scale) || *scale <= 0.0)
            throw std::runtime_error("Clearance requires a BIM source with verified length units.");
          check.clearanceMetresPerWorldUnit = *scale;
          thresholdWorld = *threshold / *scale;
          toleranceWorld = toleranceMeters.value_or(std::min(1e-6, *threshold * 1e-3)) / *scale;
          if (!std::isfinite(*thresholdWorld) || *thresholdWorld <= 0.0)
            throw std::runtime_error("The clearance is outside the range supported at this BIM scale.");
        }
        return BimClashCheck::Input{snapshotClashElements(model, request), thresholdWorld, toleranceWorld};
      },
      [](const BimClashCheck::Input& input, std::stop_token stop) {
        if (input.thresholdWorld)
          return FindBimClearanceViolations(input.elements, *input.thresholdWorld, input.toleranceWorld, stop);
        return FindBimHardClashes(input.elements, stop);
      });
}

void RendererFrontend::cancelBimClash() {
  bimClash_.cancel();
}

void RendererFrontend::pollBimClash(bool wait) {
  bimClash_.poll(bimAnalysisRevision(subs_.bimManager.get()), wait);
  if (pendingCoordination_ && !bimClash_.busy()) finishBimCoordination();
  if (!pendingCoordination_ && !bimClashMatchesScene()) coordinationRunId_.clear();
}

void RendererFrontend::publishBimClashUi() {
  publishBimCoordination();
  if (!subs_.guiManager || !bimClash_.consumeChange()) return;
  container::ui::BimHardClashUiState state;
  state.running = bimClash_.busy();
  state.status = bimClash_.stopping() ? BimClashCheck::stoppingMessage : bimClash_.message();
  state.minimumClearanceMeters = bimClash_.check().minimumClearanceMeters;
  if (bimClash_.result() && bimClashMatchesScene()) {
    state.scannedPairs = bimClash_.result()->checkedPairs;
    state.invalidElements = bimClash_.result()->skipped.size();
    state.failedPairs = bimClash_.result()->failedPairs.size();
    state.pairLimitReached = bimClash_.result()->pairLimitReached;
    const auto& model = *subs_.bimManager;
    const auto metadata = model.elementMetadata();
    state.rows.reserve(bimClash_.result()->hits.size());
    for (const auto& hit : bimClash_.result()->hits) {
      auto& row = state.rows.emplace_back(ui::BimHardClashResultRow{hit.firstObjectIndex, hit.secondObjectIndex,
          bimElementId(metadata[hit.firstObjectIndex]),
          bimElementId(metadata[hit.secondObjectIndex]), cubicMetres(model, hit.volume)});
      if (hit.clearance) {
        row.clearanceMeters = hit.clearance->distance * bimClash_.check().clearanceMetresPerWorldUnit;
        row.clearanceRelation = clearanceRelationLabel(hit.clearance->relation);
      }
    }
    state.skipped.reserve(bimClash_.result()->skipped.size());
    for (const auto& element : bimClash_.result()->skipped) {
      state.skipped.push_back({bimElementId(metadata[element.objectIndex]), element.reason});
    }
  }
  subs_.guiManager->setBimHardClashState(std::move(state));
}

void RendererFrontend::processBimClashUi() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  try {
    if (gui.consumeBimHardClashCancelRequest()) cancelBimClash();
    if (const auto command = gui.consumeBimCoordinationCommand()) executeBimCoordination(*command);
    if (const auto request = gui.consumeBimHardClashRunRequest()) startBimClash(*request);
    if (const auto row = gui.consumeBimHardClashSelectRequest()) selectBimClash(*row);
    if (const auto request = gui.consumeBimHardClashSaveViewpointRequest()) {
      const auto path = container::util::pathFromUtf8(request->path);
      saveBimClashViewpoint(request->rowIndex, path);
      gui.setStatusMessage("Saved BIM review viewpoint to " + request->path);
    }
  } catch (const std::exception& error) {
    gui.setStatusMessage(error.what());
  }
}

void RendererFrontend::selectBimClash(size_t row) {
  if (!bimClashMatchesScene() || !bimClash_.result() || row >= bimClash_.result()->hits.size() || !subs_.cameraController)
    throw std::runtime_error("The selected clash is no longer available");
  if (gltfAnimationCameraNode_) {
    if (renderSetupPreview_)
      throw std::invalid_argument("Deactivate the render setup before framing a clash or clearance result");
    (void)setGltfCameraNode(std::nullopt);
  }
  const auto& hit = bimClash_.result()->hits[row];
  const auto center = glm::vec3((hit.boundsMin + hit.boundsMax) * 0.5);
  const auto radius = static_cast<float>(glm::length(hit.boundsMax - hit.boundsMin) * 0.5);
  selectBimObject(hit.firstObjectIndex);
  subs_.cameraController->setSelectionPivotOverride({.center = center, .radius = radius, .valid = true});
  subs_.cameraController->frameNodeOrScene(container::scene::SceneGraph::kInvalidNode);
  refreshCameraData();
  bimClash_.selected = row;
}

bool RendererFrontend::selectedBimClashMarker(BimCoordinationOverlayClashPair& marker) const {
  if (!bimClash_.selected || !bimClashMatchesScene()) return false;
  const auto& hit = bimClash_.result()->hits[*bimClash_.selected];
  marker = {.primaryObjectIndex = hit.firstObjectIndex, .secondaryObjectIndex = hit.secondObjectIndex,
            .hasPosition = true, .position = glm::vec3(hit.position),
            .label = hit.clearance ? "Clearance violation" : "Hard clash"};
  return true;
}

void RendererFrontend::drawBimClearanceReview(const ui::GuiPanelBounds& viewport,
                                             const glm::mat4& viewProjection) const {
  if (!bimClash_.selected || !bimClashMatchesScene() || captureBimAnnotations_ ||
      !subs_.guiManager->bimLayerVisibilityState().clashLayerVisible) return;
  const auto& hit = bimClash_.result()->hits[*bimClash_.selected];
  if (hit.clearance) {
    const auto& witness = *hit.clearance;
    subs_.guiManager->drawBimClearanceOverlay(viewport, viewProjection, glm::vec3(witness.first),
        glm::vec3(witness.second), witness.distance * bimClash_.check().clearanceMetresPerWorldUnit,
        clearanceRelationLabel(witness.relation));
  }
}

void RendererFrontend::saveBimClashViewpoint(size_t row, const std::filesystem::path& path,
                                             util::BimCoordinationCheck* check,
                                             util::BimCoordinationFinding* finding) {
  if (!bimClashMatchesScene() || bimClash_.selected != row || path.empty())
    throw std::runtime_error("Select a clash and provide a BCF viewpoint path");
  const auto& hit = bimClash_.result()->hits[row];
  const auto first = subs_.bimManager->elementMetadata()[hit.firstObjectIndex];
  const auto second = subs_.bimManager->elementMetadata()[hit.secondObjectIndex];
  auto snapshot = currentViewpointSnapshot();
  snapshot.label = "Hard clash " + bimElementId(first) + " / " + bimElementId(second);
  snapshot.selectedBimObjectIndex = first.objectIndex;
  snapshot.selectedBimGuid = first.guid;
  snapshot.selectedBimSourceId = first.sourceId;
  snapshot.selectedBimType = first.type;
  snapshot.additionalBimSelections.clear();
  snapshot.additionalBimSelections.push_back({std::string(second.guid), std::string(second.sourceId)});
  container::ui::bcf::BcfViewpointMarkup markup;
  if (hit.clearance) {
    const auto& witness = *hit.clearance;
    snapshot.label = std::format("Clearance {} / {} ({:.6g} mm, minimum {:.6g} mm, {})",
        bimElementId(first), bimElementId(second), witness.distance * bimClash_.check().clearanceMetresPerWorldUnit * 1000.0,
        *bimClash_.check().minimumClearanceMeters * 1000.0, clearanceRelationLabel(witness.relation));
    markup.lines.push_back({.guid = container::ui::bcf::StablePinGuid(first.guid, first.sourceId, snapshot.label),
                            .start = glm::vec3(witness.first), .end = glm::vec3(witness.second),
                            .color = {0.35f, 0.8f, 1.0f}, .label = snapshot.label});
  }
  markup.pins.push_back({.guid = container::ui::bcf::StablePinGuid(first.guid, first.sourceId, snapshot.label),
                         .label = snapshot.label, .hasLocation = true, .location = glm::vec3(hit.position),
                         .ifcGuid = std::string(first.guid), .sourceId = std::string(first.sourceId)});
  if (check && finding) {
    if (snapshot.presentation) snapshot.presentation->layers.clashLayerVisible = true;
    if (ifcFederationWorkspaceKey().empty()) {
      const auto& source = check->latest->sources.at(0).sourceKey;
      snapshot.selectedBimSourceId = geometry::ifc::QualifyIfcFederationSourceId(source, first.sourceId);
      snapshot.additionalBimSelections.front().sourceId =
          geometry::ifc::QualifyIfcFederationSourceId(source, second.sourceId);
      markup.pins.front().sourceId = snapshot.selectedBimSourceId;
    }
    snapshot.label = check->name + " / " + snapshot.label;
    const auto comment = std::format("{} · run {} · {} · {}\n{}",
        check->name, check->latest->revision, util::BimCoordinationLifecycleName(finding->lifecycle),
        util::BimCoordinationDispositionName(finding->disposition()),
        finding->reviews.empty() ? std::string{} : finding->reviews.back().note);
    finding->topicGuid = ui::bcf::SaveCoordinationTopic(path, check->id, finding->topicGuid,
                                                       snapshot, markup, comment);
    return;
  }
  if (!container::ui::bcf::SaveVisualizationInfo(snapshot, markup, path))
    throw std::runtime_error("Could not write the BCF clash viewpoint");
}

void RendererFrontend::applyCaptureBimClash(const container::temporal::CaptureBimClash& request) {
  using Action = container::temporal::CaptureBimClash::Action;
  using Command = ui::BimCoordinationCommand;
  const auto saved = [&](Command::Action action) {
    auto it = std::ranges::find(*coordinationChecks_, request.check, &util::BimCoordinationCheck::id);
    if (it == coordinationChecks_->end()) {
      if (std::ranges::count(*coordinationChecks_, request.check, &util::BimCoordinationCheck::name) != 1)
        throw std::invalid_argument("Provide a unique saved check name or ID.");
      it = std::ranges::find(*coordinationChecks_, request.check, &util::BimCoordinationCheck::name);
    }
    executeBimCoordination({.action = action, .id = it->id, .name = request.name, .note = request.note,
                            .path = request.path, .finding = request.result, .disposition = request.disposition});
  };
  switch (request.action) {
  case Action::Run:
    saved(Command::Action::Run);
    if (request.cancel && pendingCoordination_) cancelBimClash();
    if (request.wait) pollBimClash(true);
    break;
  case Action::Rename: saved(Command::Action::Rename); break;
  case Action::Duplicate: saved(Command::Action::Duplicate); break;
  case Action::Delete: saved(Command::Action::Delete); break;
  case Action::Review: saved(Command::Action::Review); break;
  case Action::Frame: saved(Command::Action::Frame); break;
  case Action::Topic: saved(Command::Action::Topic); break;
  case Action::Report: saved(Command::Action::Report); break;
  case Action::Create:
  case Action::Start: {
    const auto group = [](const std::string& category, const std::vector<std::string>& guids)
        -> container::ui::BimHardClashGroup {
      if (!category.empty()) return {category};
      ClashGroupMembers members;
      members.reserve(guids.size());
      for (const auto& guid : guids) members.push_back({.guid = guid});
      return {std::move(members)};
    };
    ui::BimHardClashRunRequest groups{group(request.categoryA, request.guidsA),
                                     group(request.categoryB, request.guidsB), request.minimumClearanceMeters};
    if (request.action == Action::Create)
      executeBimCoordination({.action = Command::Action::Create, .name = request.name, .groups = std::move(groups)});
    else startBimClash(groups);
    if (request.wait) pollBimClash(true);
    break;
  }
  case Action::Cancel: cancelBimClash(); break;
  case Action::Wait: pollBimClash(true); break;
  case Action::Select:
    selectBimClash(request.result);
    captureBimAnnotations_.reset();
    break;
  case Action::Export:
    if (!bimClash_.selected) throw std::runtime_error("Capture BIM clash export requires a selected result");
    saveBimClashViewpoint(*bimClash_.selected, container::util::pathFromUtf8(request.path));
    break;
  }
}

void RendererFrontend::appendBimClashTelemetry(nlohmann::json& json) const {
  if (!coordinationChecks_->empty()) {
    auto& history = json["coordinationChecks"] = nlohmann::json::array();
    for (const auto& check : *coordinationChecks_) {
      history.push_back({{"id", check.id}, {"name", check.name}, {"findings", check.findings.size()},
          {"revision", check.latest ? check.latest->revision : 0},
          {"complete", check.latest && util::BimCoordinationRunComplete(*check.latest)},
          {"live", coordinationRunId_ == check.id && !pendingCoordination_ && bimClashMatchesScene() &&
                   static_cast<bool>(bimClash_.result())}, {"dirty", coordinationDirty_}});
    }
  }
  if (!bimClash_.source() && bimClash_.message().empty() && (!subs_.bimManager || !subs_.bimManager->hasScene())) return;
  auto& state = json["bimClash"];
  state = {{"checkedPairs", 0}, {"failedPairs", 0}, {"skippedElements", 0},
           {"pairLimitReached", false}, {"selected", nullptr}, {"markerDrawCount", 0},
           {"pairs", nlohmann::json::array()}};
  appendBimAnalysisState(state, bimClash_);
  if (!bimClashMatchesScene()) return;
  const auto& result = bimClash_.result();
  if (bimClash_.check().minimumClearanceMeters) {
    state["minimumClearanceMeters"] = *bimClash_.check().minimumClearanceMeters;
    state["candidateTests"] = result ? result->candidateTests : 0;
    state["candidatePairs"] = result ? result->candidatePairs : 0;
    state["bvhTests"] = result ? result->clearanceBvhTests : 0;
    state["triangleTests"] = result ? result->triangleTests : 0;
    state["booleanPairs"] = result ? result->booleanPairs : 0;
  }
  if (!result) return;
  const auto& model = *subs_.bimManager;
  state["checkedPairs"] = result->checkedPairs;
  state["failedPairs"] = result->failedPairs.size();
  state["skippedElements"] = result->skipped.size();
  state["pairLimitReached"] = result->pairLimitReached;
  if (bimClash_.selected) {
    state["selected"] = *bimClash_.selected;
    if (!captureBimAnnotations_)
      state["markerDrawCount"] = model.coordinationMarkerDrawData().clashDrawCommands.size();
  }
  for (const auto& hit : result->hits) {
    const auto first = model.elementMetadata()[hit.firstObjectIndex];
    const auto second = model.elementMetadata()[hit.secondObjectIndex];
    state["pairs"].push_back({{"objects", {bimElementId(first), bimElementId(second)}},
        {"objectIndices", {hit.firstObjectIndex, hit.secondObjectIndex}}, {"volume", cubicMetres(model, hit.volume)},
        {"position", {hit.position.x, hit.position.y, hit.position.z}}});
    if (hit.clearance) {
      const auto& witness = *hit.clearance;
      state["pairs"].back()["clearance"] = {
          {"relation", clearanceRelationLabel(witness.relation)},
          {"distanceMeters", witness.distance * bimClash_.check().clearanceMetresPerWorldUnit},
          {"firstPoint", {witness.first.x, witness.first.y, witness.first.z}},
          {"secondPoint", {witness.second.x, witness.second.y, witness.second.z}},
          {"sourceIds", {std::string(first.sourceId), std::string(second.sourceId)}}};
    }
  }
}

}  // namespace container::renderer
