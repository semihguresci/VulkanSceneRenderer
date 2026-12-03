#include "Container/utility/AssistantLightEditPanel.h"

#include "Container/utility/A2uiPanel.h"

#include <imgui.h>

#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <utility>

namespace container::ui::assistant {
namespace {

using Json = nlohmann::json;
using Status = LightIntensityProposalStatus;
using Kind = LightIntensityActionKind;
constexpr std::string_view kSurfaceId = "light-edit";

std::string formatIntensity(float value) {
  return std::format("{:.{}g}", value, std::numeric_limits<float>::max_digits10);
}

std::optional<double> parseDraft(std::string_view text) {
  if (text.empty()) return std::nullopt;
  double value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value) ||
      value < kMinLightIntensity || value > kMaxLightIntensity) return std::nullopt;
  return value;
}

bool sameSelection(const std::optional<LightIntensityContext>& first,
                   const std::optional<LightIntensityContext>& second) {
  if (!first || !second) return first.has_value() == second.has_value();
  return first->target == second->target && first->sceneRevision == second->sceneRevision &&
         first->selectionRevision == second->selectionRevision && first->intensity == second->intensity;
}

std::string_view statusText(Status status) {
  switch (status) {
    case Status::Idle:
    case Status::Pending: return {};
    case Status::Invalid: return "Enter a different intensity within the allowed range.";
    case Status::Rejected: return "Preview rejected.";
    case Status::Stale: return "The light selection or scene changed. Preview the edit again.";
    case Status::Queued:
    case Status::Applying: return "Applying change…";
    case Status::Applied: return "Last proposal applied.";
    case Status::Failed: return "The editor could not apply the light edit. Preview the edit again.";
  }
  return {};
}

Json contextModel(const LightIntensityContext& context) {
  const auto& target = context.target;
  const auto& revision = context.sceneRevision;
  return {{"label", context.lightLabel},
          {"intensity", context.intensity},
          {"displayIntensity", formatIntensity(context.intensity)},
          {"unit", lightIntensityUnitLabel(context.unit)},
          {"target", {{"ownerIdentity", target.ownerIdentity}, {"assetIdentity", target.assetIdentity},
                      {"graphIdentity", target.graphIdentity}, {"scene", target.scene},
                      {"incarnation", target.incarnation}, {"revision", target.revision},
                      {"type", static_cast<std::uint32_t>(target.id.type)},
                      {"source", static_cast<std::uint32_t>(target.id.source)}, {"index", target.id.index}}},
          {"sceneRevision", {{"graph", revision.graph}, {"geometry", revision.geometry},
                            {"material", revision.material}, {"bim", revision.bim}}},
          {"selectionRevision", context.selectionRevision}};
}

Json binding(std::string_view path) { return {{"@path", path}}; }

Json value(std::string_view id, std::string_view label, std::string_view path, std::string_view unit = {}) {
  Json result{{"id", id}, {"component", "Value"}, {"label", label}, {"value", binding(path)}};
  if (!unit.empty()) result["unit"] = unit;
  return result;
}

Json button(std::string_view id, std::string_view label, std::string_view action, bool enabled) {
  return {{"id", id}, {"component", "Button"}, {"label", label}, {"enabled", enabled},
          {"action", {{"functionCall", {{"@call", action}}}}}};
}

} // namespace

std::string LightEditPanel::draft() const {
  const auto surface = surfaces_.surfaces().find(kSurfaceId);
  if (surface == surfaces_.surfaces().end()) return {};
  return surface->second.dataModel.value("draft", std::string{});
}

void LightEditPanel::project(const LightIntensityView& view) {
  std::string draftText = draft();
  if (!sameSelection(selected_, view.selected)) {
    if (!surfaces_.surfaces().empty()) (void)surfaces_.beginSession();
    selected_ = view.selected;
    draftText = selected_ ? formatIntensity(selected_->intensity) : std::string{};
  }
  const auto id = view.proposal ? std::optional{view.proposal->id} : std::nullopt;
  if (id && id != proposalId_) draftText = formatIntensity(view.proposal->intensityAfter);
  proposalId_ = id;

  auto components = Json::array();
  auto children = Json::array();
  const auto add = [&](Json component) {
    children.push_back(component.at("id"));
    components.push_back(std::move(component));
  };
  Json model{{"draft", draftText}, {"minimum", kMinLightIntensity}, {"maximum", kMaxLightIntensity}};
  const auto parsed = parseDraft(draftText);
  auto status = statusText(view.status);
  const bool busy = view.status == Status::Queued || view.status == Status::Applying;
  if (!view.selected) {
    add({{"id", "noSelection"}, {"component", "Text"}, {"text", "Select an editable light in Scene Controls."}});
  } else {
    const auto& selected = *view.selected;
    const auto unit = lightIntensityUnitLabel(selected.unit);
    const bool changed = parsed && static_cast<float>(*parsed) != selected.intensity;
    model["selected"] = contextModel(selected);
    model["rangeText"] = formatIntensity(kMinLightIntensity) + " to " + formatIntensity(kMaxLightIntensity);
    add(value("selectedLight", "Selected light", "/selected/label"));
    add(value("currentIntensity", "Current intensity", "/selected/displayIntensity", unit));
    if (view.proposal) {
      const auto& proposal = *view.proposal;
      const auto beforeUnit = lightIntensityUnitLabel(proposal.before.unit);
      model["proposal"] = {{"id", proposal.id}, {"startingContext", contextModel(proposal.before)},
                           {"intensityAfter", proposal.intensityAfter},
                           {"displayAfter", formatIntensity(proposal.intensityAfter)}};
      components.push_back(value("beforeIntensity", "Before", "/proposal/startingContext/displayIntensity", beforeUnit));
      components.push_back(value("afterIntensity", "After", "/proposal/displayAfter", beforeUnit));
      add({{"id", "diff"}, {"component", "Row"}, {"children", {"beforeIntensity", "afterIntensity"}}});
    }
    if (!busy) {
      add({{"id", "intensityDraft"}, {"component", "NumberInput"}, {"label", "Proposed intensity"},
           {"unit", unit}, {"value", binding("/draft")}, {"minimum", kMinLightIntensity}, {"maximum", kMaxLightIntensity}});
      add(value("allowedRange", "Allowed range", "/rangeText", unit));
    }
    if (!parsed) status = "Enter an intensity within the allowed range.";
    if (view.proposal) {
      const bool matches = parsed && static_cast<float>(*parsed) == view.proposal->intensityAfter;
      components.push_back(button("revise", "Revise preview", "reviseLightIntensity",
                                  !busy && changed && (!matches || view.status == Status::Invalid)));
      components.push_back(button("apply", "Apply change", "applyLightIntensity", matches && view.status == Status::Pending));
      components.push_back(button("reject", "Reject preview", "rejectLightIntensity", !busy));
      add({{"id", "actions"}, {"component", "Row"}, {"children", {"revise", "apply", "reject"}}});
    } else {
      add(button("preview", "Preview change", "previewLightIntensity", changed && !busy));
    }
  }
  if (!status.empty()) {
    model["status"] = status;
    add({{"id", "status"}, {"component", "Text"}, {"text", binding("/status")}});
  }
  components.push_back({{"id", "root"}, {"component", "Column"}, {"children", std::move(children)}});

  if (surfaces_.surfaces().empty()) {
    if (surfaces_.apply(surfaces_.generation(), {{"version", "1.0"}, {"createSurface", {
         {"surfaceId", kSurfaceId}, {"catalogId", a2ui::kLocalLightEditCatalogId},
         {"dataModel", std::move(model)}, {"components", components}}}})) {
      components_ = std::move(components);
    }
    return;
  }
  const auto session = surfaces_.generation();
  if (model != surfaces_.surfaces().begin()->second.dataModel)
    (void)surfaces_.apply(session, {{"version", "1.0"}, {"updateDataModel", {
        {"surfaceId", kSurfaceId}, {"value", std::move(model)}}}});
  if (components != components_ && surfaces_.apply(session, {{"version", "1.0"}, {"updateComponents", {
        {"surfaceId", kSurfaceId}, {"components", components}}}})) {
    components_ = std::move(components);
  }
}

void LightEditPanel::draw(const LightIntensityTool& tool) {
  if (!tool) {
    ImGui::TextUnformatted("Light editing is unavailable.");
    return;
  }
  if (!opened_) {
    (void)surfaces_.beginSession();
    opened_ = true;
  }
  const auto view = tool({Kind::Inspect});
  project(view);
  a2ui::drawSurfaces(surfaces_, surfaces_.generation(), [&](a2ui::Action action) {
    const auto intensity = parseDraft(draft());
    const auto proposal = view.proposal ? view.proposal->id : 0;
    switch (action) {
      case a2ui::Action::PreviewLightIntensity:
        if (intensity && !proposal) (void)tool({Kind::Preview, 0, *intensity});
        break;
      case a2ui::Action::ReviseLightIntensity:
        if (intensity && proposal) (void)tool({Kind::Revise, proposal, *intensity});
        break;
      case a2ui::Action::ApplyLightIntensity:
        // The text field may have changed on the same frame as the button.
        if (proposal && intensity && static_cast<float>(*intensity) == view.proposal->intensityAfter)
          (void)tool({Kind::Apply, proposal});
        break;
      case a2ui::Action::RejectLightIntensity:
        if (proposal) (void)tool({Kind::Reject, proposal});
        break;
      case a2ui::Action::RefreshGpuTimings: break;
    }
  }, "Light intensity");
  if (!surfaces_.lastError().empty()) ImGui::TextWrapped("%s", surfaces_.lastError().c_str());
}

void LightEditPanel::close(const LightIntensityTool& tool) {
  if (!opened_) return;
  if (tool) (void)tool({Kind::Close});
  surfaces_.cancelSession();
  components_ = nullptr;
  selected_.reset();
  proposalId_.reset();
  opened_ = false;
}

} // namespace container::ui::assistant
