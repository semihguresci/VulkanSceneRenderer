#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdio>
#include <stdexcept>

namespace container::ui {
namespace {

using util::InspectionOutcome;
using util::InspectionUnit;

constexpr std::array kInspectionUnits{
    InspectionUnit::Meters, InspectionUnit::Centimeters, InspectionUnit::Millimeters,
    InspectionUnit::SquareMeters, InspectionUnit::SquareCentimeters, InspectionUnit::SquareMillimeters,
    InspectionUnit::CubicMeters, InspectionUnit::CubicCentimeters, InspectionUnit::CubicMillimeters,
    InspectionUnit::Degrees, InspectionUnit::Radians};
constexpr const char *kInspectionFilePopup = "Inspection file###ReviewInspectionFile";

std::string InspectionValue(std::optional<double> value, InspectionUnit unit, bool signedValue = false) {
  if (!value)
    return "Unavailable";
  char text[64];
  std::snprintf(text, sizeof(text), signedValue ? "%+.12g" : "%.12g", *value == 0.0 ? 0.0 : *value);
  return std::string(text) + " " + std::string(util::InspectionUnitLabel(unit));
}

constexpr ImVec4 kInspectionPassColor{0.51f, 0.87f, 0.64f, 1.0f};
constexpr ImVec4 kInspectionPendingColor{0.98f, 0.77f, 0.43f, 1.0f};
constexpr ImVec4 kInspectionErrorColor{1.0f, 0.57f, 0.55f, 1.0f};

ImVec4 InspectionOutcomeColor(InspectionOutcome outcome) {
  if (outcome == InspectionOutcome::Pass) return kInspectionPassColor;
  return outcome == InspectionOutcome::Indeterminate ? kInspectionPendingColor : kInspectionErrorColor;
}

void InspectionInlineButton(const char *label) {
  const auto &style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float needed = ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
  if (ImGui::GetItemRectMax().x + needed < right) ImGui::SameLine();
}

const char *InspectionCameraStatusLabel(ReviewInspectionCameraStatus status) {
  switch (status) {
    case ReviewInspectionCameraStatus::Loading: return "Verifying recording";
    case ReviewInspectionCameraStatus::Missing: return "Recording missing";
    case ReviewInspectionCameraStatus::Changed: return "Recording revision changed";
    case ReviewInspectionCameraStatus::Unavailable: return "Recording unavailable";
    case ReviewInspectionCameraStatus::Unsynchronized: return "Unsynchronized camera";
    case ReviewInspectionCameraStatus::Gap: return "Recording gap";
    case ReviewInspectionCameraStatus::Outside: return "Outside the available interval";
    case ReviewInspectionCameraStatus::Available: return "Recorded frame available";
  }
  return "Recording unavailable";
}

const char *InspectionCameraClockLabel(std::string_view clock) {
  if (clock == "ros") return "ROS acquisition";
  if (clock == "rtcp") return "RTCP sender";
  if (clock == "hostReceive") return "Host receive";
  return "Unmapped";
}

void DrawInspectionInterval(const char *label, std::optional<int64_t> start, std::optional<int64_t> end) {
  if (start && end) {
    ImGui::TextWrapped("%s [%lld, %lld) ns", label, static_cast<long long>(*start), static_cast<long long>(*end));
  } else if (start) {
    ImGui::TextWrapped("%s starts at %lld ns", label, static_cast<long long>(*start));
  } else if (end) {
    ImGui::TextWrapped("%s ends at %lld ns", label, static_cast<long long>(*end));
  }
}

void DrawInspectionCameraEvidence(const ReviewInspectionCameraEvidence &camera) {
  const auto label = InspectionCameraStatusLabel(camera.status);
  ImGui::TextColored(camera.status == ReviewInspectionCameraStatus::Available ? kInspectionPassColor : kInspectionPendingColor,
                     "%s", label);
  if (!camera.detail.empty()) ImGui::TextWrapped("%s", camera.detail.c_str());
  if (!camera.clockDomain.empty()) {
    ImGui::TextWrapped("Source clock  %s", InspectionCameraClockLabel(camera.clockDomain));
    if (camera.hasClockMapping && camera.sourceAnchorNs && camera.sessionAnchorNs) {
      ImGui::TextWrapped("Mapping  %lld ns source to %lld ns session", static_cast<long long>(*camera.sourceAnchorNs),
                         static_cast<long long>(*camera.sessionAnchorNs));
    } else if (!camera.hasClockMapping) {
      ImGui::TextDisabled("Session clock mapping unavailable");
    }
  }
  DrawInspectionInterval(camera.sessionTime ? "Available session interval" : "Available media interval",
                         camera.availableStartNs, camera.availableEndNs);
  if (camera.sessionTime) {
    if (camera.mediaEndNs) DrawInspectionInterval("Independent media interval", 0, camera.mediaEndNs);
  } else {
    DrawInspectionInterval("Mapped session interval", camera.firstSessionNs, camera.endSessionNs);
  }
  if (camera.status == ReviewInspectionCameraStatus::Gap) {
    DrawInspectionInterval("Gap", camera.gapStartNs, camera.gapEndNs);
    if (!camera.gapReason.empty()) ImGui::TextWrapped("Gap reason  %s", camera.gapReason.c_str());
  }
  if (const auto &frame = camera.frame) {
    ImGui::TextWrapped("Frame %llu  ·  Index %zu  ·  Segment %u",
                       static_cast<unsigned long long>(frame->frameId), frame->frameIndex, frame->segmentOrdinal);
    ImGui::TextWrapped("PTS %lld  ·  Duration %lld ticks  ·  Time base %d/%d s",
                       static_cast<long long>(frame->pts), static_cast<long long>(frame->durationPts),
                       frame->timeBaseNumerator, frame->timeBaseDenominator);
    DrawInspectionInterval("Frame session interval", frame->sessionNs, frame->sessionEndNs);
    DrawInspectionInterval("Frame media interval", frame->mediaNs, frame->mediaEndNs);
  }
}

void InspectionDouble(const char *label, double &value) {
  ImGui::TextUnformatted(label);
  ImGui::PushID(label);
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputDouble("##Value", &value, 0.0, 0.0, "%.12g");
  ImGui::PopID();
}

const ReviewInspectionRow *InspectionRow(std::span<const ReviewInspectionRow> rows, std::optional<uint32_t> id) {
  if (!id)
    return nullptr;
  const auto row = std::ranges::find_if(rows, [&](const auto &candidate) { return candidate.characteristic.id == *id; });
  return row != rows.end() ? &*row : nullptr;
}

void DrawInspectionProvenance(const char *title, const util::InspectionObservationProvenance *provenance) {
  ImGui::TextUnformatted(title);
  if (!provenance) {
    ImGui::TextDisabled("No observation recorded");
    return;
  }
  ImGui::TextWrapped("%s", provenance->origin == util::InspectionObservationOrigin::ModelGeometry
      ? "Model geometry" : "Registered survey");
  if (!provenance->reference.empty())
    ImGui::TextWrapped("Reference  %s", provenance->reference.c_str());
  if (!provenance->registration.empty())
    ImGui::TextWrapped("Registration  %s", provenance->registration.c_str());
  for (const auto &source : provenance->sources)
    ImGui::TextWrapped("%s  ·  SHA-256 %s", source.sourceKey.c_str(), source.fingerprint.digest.c_str());
}

InspectionUnit InspectionDraftUnit(const util::ReviewMeasurement &measurement) {
  using Canonical = util::ReviewMeasurementCanonicalUnit;
  using Display = util::ReviewMeasurementDisplayUnit;
  if (measurement.canonicalUnit == Canonical::Radians)
    return measurement.displayUnit == Display::Radians ? InspectionUnit::Radians : InspectionUnit::Degrees;
  const auto display = measurement.displayUnit == Display::Meters ? 0U : measurement.displayUnit == Display::Centimeters ? 1U : 2U;
  switch (measurement.canonicalUnit) {
  case Canonical::SquareMeters:
  case Canonical::SquareRendererUnits: return kInspectionUnits[3 + display];
  case Canonical::CubicMeters:
  case Canonical::CubicRendererUnits: return kInspectionUnits[6 + display];
  default: return kInspectionUnits[display];
  }
}
}  // namespace

void GuiManager::setReviewInspectionUiState(ReviewInspectionUiState state) {
  if (reviewInspectionUiState_.documentGeneration != state.documentGeneration) {
    reviewInspectionRequest_.reset();
    reviewInspectionAdding_ = false;
    reviewInspectionShowDraft_ = false;
    reviewInspectionFocusDraft_ = false;
    reviewInspectionDraft_ = {};
    selectedInspectionCharacteristicId_.reset();
    inspectionMeasurementChoice_.reset();
    reviewInspectionFileAction_.reset();
    reviewInspectionFileRequested_ = false;
    reviewInspectionRemoveId_.reset();
  }
  if (reviewInspectionAdding_ && (state.focusId || state.statusIsError)) {
    reviewInspectionAdding_ = false;
    if (state.focusId && !state.statusIsError) {
      reviewInspectionShowDraft_ = false;
      reviewInspectionDraft_ = {};
    }
  }
  const auto *focused = InspectionRow(state.rows, state.focusId);
  if (!focused && !InspectionRow(state.rows, selectedInspectionCharacteristicId_) && !state.rows.empty())
    focused = &state.rows.front();
  if (focused) {
    selectedInspectionCharacteristicId_ = focused->characteristic.id;
    inspectionMeasurementChoice_ = focused->characteristic.measurementId;
  } else if (state.rows.empty()) {
    selectedInspectionCharacteristicId_.reset();
    inspectionMeasurementChoice_.reset();
  }
  reviewInspectionUiState_ = std::move(state);
}

void GuiManager::openReviewInspectionSheet(std::optional<uint32_t> measurementId) {
  reviewInspectionVisible_ = true;
  reviewInspectionFocus_ = true;
  if (!measurementId || reviewInspectionAdding_)
    return;
  if (const auto *measurement = measurementAnnotation(*measurementId)) {
    if (!reviewInspectionShowDraft_) {
      reviewInspectionDraft_ = {};
      reviewInspectionDraft_.name = measurement->name;
      reviewInspectionDraft_.unit = InspectionDraftUnit(*measurement);
    }
    reviewInspectionDraft_.measurementId = *measurementId;
    reviewInspectionShowDraft_ = true;
    reviewInspectionFocusDraft_ = true;
  }
}

void GuiManager::drawReviewInspectionMeasurementChoice(const char *id, std::optional<uint32_t> &measurementId, bool allowNone) {
  const auto *current = measurementId ? measurementAnnotation(*measurementId) : nullptr;
  const auto preview = current ? current->name : measurementId ? "Missing saved measurement" : "Choose a saved measurement";
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo(id, preview.c_str())) {
    if (allowNone && ImGui::Selectable("No measurement", !measurementId))
      measurementId.reset();
    for (const auto &saved : savedMeasurements_) {
      const auto &record = saved.record;
      auto label = record.name;
      if (record.status != util::ReviewMeasurementStatus::Verified) {
        label += "  ·  ";
        label += util::ReviewMeasurementStatusLabel(record.status);
      }
      label += "###SavedInspectionMeasurement";
      ImGui::PushID(static_cast<int>(record.id));
      if (ImGui::Selectable(label.c_str(), record.id == measurementId))
        measurementId = record.id;
      if (record.id == measurementId)
        ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
}

void GuiManager::drawReviewInspectionRuleDraft() {
  ImGui::SeparatorText("New characteristic");
  ImGui::TextUnformatted("Characteristic name");
  ImGui::BeginDisabled(reviewInspectionAdding_);
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (std::exchange(reviewInspectionFocusDraft_, false))
    ImGui::SetKeyboardFocusHere();
  ImGui::InputText("##InspectionName", &reviewInspectionDraft_.name);
  ImGui::TextUnformatted("Rule unit");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo("##InspectionUnit", util::InspectionUnitLabel(reviewInspectionDraft_.unit).data())) {
    for (const auto unit : kInspectionUnits) {
      const bool selected = unit == reviewInspectionDraft_.unit;
      if (ImGui::Selectable(util::InspectionUnitLabel(unit).data(), selected))
        reviewInspectionDraft_.unit = unit;
      if (selected)
        ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  InspectionDouble("Nominal", reviewInspectionDraft_.nominal);
  InspectionDouble("Lower deviation (≤ 0)", reviewInspectionDraft_.lowerDeviation);
  ImGui::Checkbox("Include lower limit", &reviewInspectionDraft_.includeLower);
  InspectionDouble("Upper deviation (≥ 0)", reviewInspectionDraft_.upperDeviation);
  ImGui::Checkbox("Include upper limit", &reviewInspectionDraft_.includeUpper);
  ImGui::TextUnformatted("Initial measurement (optional)");
  drawReviewInspectionMeasurementChoice("##InitialInspectionMeasurement", reviewInspectionDraft_.measurementId, true);

  const auto &name = reviewInspectionDraft_.name;
  const bool validName = !name.empty() && name.size() <= 512 &&
      std::ranges::none_of(name, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
  const bool validRule = util::IsValidInspectionRule(reviewInspectionDraft_);
  if (!validName && !name.empty())
    ImGui::TextWrapped("Enter a name of up to 512 UTF-8 bytes without control characters.");
  if (!validRule)
    ImGui::TextWrapped("Enter finite values and signed deviations. Equal limits require both endpoints to be included.");
  const auto measurementId = reviewInspectionDraft_.measurementId;
  const bool missing = measurementId && !measurementAnnotation(*measurementId);
  ImGui::BeginDisabled(!validName || !validRule || missing || reviewInspectionUiState_.busy || reviewInspectionRequest_);
  if (ImGui::Button("Create characteristic")) {
    auto characteristic = reviewInspectionDraft_;
    characteristic.measurementId.reset();
    reviewInspectionRequest_ = ReviewInspectionRequest{.command = ReviewInspectionCommand::AddCharacteristic,
        .characteristic = std::move(characteristic), .measurementId = measurementId};
    reviewInspectionAdding_ = true;
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Cancel##InspectionDraft")) {
    reviewInspectionDraft_ = {};
    reviewInspectionShowDraft_ = false;
  }
  ImGui::EndDisabled();
}

void GuiManager::drawReviewInspectionDetails(const ReviewInspectionRow &row) {
  const auto &rule = row.characteristic;
  const auto &evaluation = row.evaluation;
  ImGui::SeparatorText("Result");
  const auto outcome = util::InspectionOutcomeLabel(evaluation.outcome);
  ImGui::PushStyleColor(ImGuiCol_Text, InspectionOutcomeColor(evaluation.outcome));
  ImGui::TextUnformatted(outcome.data(), outcome.data() + outcome.size());
  ImGui::PopStyleColor();
  if (evaluation.reason != util::InspectionIndeterminateReason::None) {
    const auto reason = util::InspectionIndeterminateReasonLabel(evaluation.reason);
    ImGui::TextWrapped("%.*s", static_cast<int>(reason.size()), reason.data());
  }
  ImGui::TextWrapped("Measured  %s", InspectionValue(evaluation.measured, rule.unit).c_str());
  ImGui::TextWrapped("Signed deviation  %s", InspectionValue(evaluation.signedDeviation, rule.unit, true).c_str());
  ImGui::TextWrapped("Nominal  %s", InspectionValue(rule.nominal, rule.unit).c_str());
  ImGui::TextWrapped("Allowed range  %c%s, %s%c", rule.includeLower ? '[' : '(',
                     InspectionValue(evaluation.lowerLimit, rule.unit).c_str(),
                     InspectionValue(evaluation.upperLimit, rule.unit).c_str(), rule.includeUpper ? ']' : ')');
  ImGui::TextWrapped("Lower deviation  %s (%s)\nUpper deviation  %s (%s)",
                     InspectionValue(rule.lowerDeviation, rule.unit, true).c_str(), rule.includeLower ? "inclusive" : "exclusive",
                     InspectionValue(rule.upperDeviation, rule.unit, true).c_str(), rule.includeUpper ? "inclusive" : "exclusive");

  ImGui::SeparatorText("Observation");
  if (rule.measurementId && !measurementAnnotation(*rule.measurementId))
    ImGui::TextWrapped("Saved measurement #%u is missing.", *rule.measurementId);
  ImGui::TextUnformatted("Saved measurement");
  drawReviewInspectionMeasurementChoice("##InspectionMeasurement", inspectionMeasurementChoice_, false);
  const bool busy = reviewInspectionUiState_.busy || reviewInspectionRequest_;
  const bool canAttach = inspectionMeasurementChoice_ && measurementAnnotation(*inspectionMeasurementChoice_) &&
      inspectionMeasurementChoice_ != rule.measurementId;
  ImGui::BeginDisabled(busy || !canAttach);
  if (ImGui::Button("Attach saved measurement"))
    reviewInspectionRequest_ = ReviewInspectionRequest{.command = ReviewInspectionCommand::AttachMeasurement,
        .characteristicId = rule.id, .measurementId = inspectionMeasurementChoice_};
  ImGui::EndDisabled();
  ImGui::BeginDisabled(busy);
  if (ImGui::Button("Attach registered survey…"))
    openReviewInspectionFileDialog(ReviewInspectionCommand::AttachSurvey, rule.id);
  ImGui::EndDisabled();

  if (ImGui::TreeNodeEx("Provenance", ImGuiTreeNodeFlags_DefaultOpen)) {
    if (evaluation.differentSourceRevision)
      ImGui::TextWrapped("The current source revision differs from the baseline.");
    DrawInspectionProvenance("Baseline observation", rule.baseline ? &*rule.baseline : nullptr);
    ImGui::Spacing();
    DrawInspectionProvenance("Current observation", evaluation.provenance ? &*evaluation.provenance : nullptr);
    ImGui::TreePop();
  }
  ImGui::BeginDisabled(busy);
  if (ImGui::SmallButton("Remove characteristic…")) {
    reviewInspectionRemoveId_ = rule.id;
    ImGui::OpenPopup("Remove characteristic");
  }
  ImGui::EndDisabled();
}

void GuiManager::drawReviewInspectionEvidence() {
  using Scope = ReviewInspectionEvidenceScope;
  using Action = ReviewInspectionEvidenceAction;
  if (!reviewInspectionEvidenceQuery_ || !reviewInspectionEvidenceDetailQuery_) {
    ImGui::TextDisabled("Inspection evidence unavailable");
    return;
  }

  const auto scopeButton = [&](const char *label, Scope scope) {
    const bool active = scope == reviewInspectionEvidenceScope_;
    if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(label)) reviewInspectionEvidenceScope_ = scope;
    if (active) ImGui::PopStyleColor();
  };
  scopeButton("All checks", Scope::All);
  InspectionInlineButton("Out of tolerance");
  scopeButton("Out of tolerance", Scope::OutOfTolerance);
  InspectionInlineButton("Selected occurrence");
  scopeButton("Selected occurrence", Scope::SelectedOccurrence);

  const auto &results = reviewInspectionEvidenceQuery_(reviewInspectionEvidenceScope_);
  if (results.documentGeneration != reviewInspectionEvidenceGeneration_) {
    reviewInspectionEvidenceGeneration_ = results.documentGeneration;
    reviewInspectionEvidenceSelection_.reset();
    reviewInspectionEvidenceTile_.reset();
  }
  if (!results.statusMessage.empty()) {
    if (results.statusIsError) ImGui::PushStyleColor(ImGuiCol_Text, kInspectionErrorColor);
    ImGui::TextWrapped("%s", results.statusMessage.c_str());
    if (results.statusIsError) ImGui::PopStyleColor();
  }
  auto selected = reviewInspectionEvidenceSelection_
      ? std::ranges::find(results.rows, *reviewInspectionEvidenceSelection_, &ReviewInspectionEvidenceResult::id)
      : results.rows.end();
  if (selected == results.rows.end()) {
    reviewInspectionEvidenceSelection_.reset();
    reviewInspectionEvidenceTile_.reset();
  }
  if (results.rows.empty()) {
    ImGui::TextDisabled("No checks match this view");
    return;
  }

  const float rowHeight = ImGui::GetTextLineHeightWithSpacing();
  const float listHeight = std::clamp(ImGui::GetContentRegionAvail().y * .38f, rowHeight * 4.0f, rowHeight * 11.0f);
  if (ImGui::BeginChild("##InspectionEvidenceResults", {0.0f, listHeight}, ImGuiChildFlags_Borders)) {
    constexpr auto tableFlags = ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg;
    if (ImGui::BeginTable("##InspectionEvidenceTable", 2, tableFlags)) {
      ImGui::TableSetupColumn("Check", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupColumn("Tolerance result", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(results.rows.size()));
      while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
          const auto &row = results.rows[static_cast<std::size_t>(index)];
          ImGui::TableNextRow();
          ImGui::TableSetColumnIndex(0);
          ImGui::PushID(static_cast<int>(row.id));
          if (ImGui::Selectable((row.name + "###InspectionEvidenceResult").c_str(),
                                reviewInspectionEvidenceSelection_ == row.id, ImGuiSelectableFlags_SpanAllColumns)) {
            if (reviewInspectionEvidenceSelection_ != row.id) reviewInspectionEvidenceTile_.reset();
            reviewInspectionEvidenceSelection_ = row.id;
            selected = results.rows.begin() + index;
          }
          ImGui::PopID();
          ImGui::TableSetColumnIndex(1);
          const auto outcome = util::InspectionOutcomeLabel(row.evaluation.outcome);
          ImGui::TextColored(InspectionOutcomeColor(row.evaluation.outcome), "%.*s", static_cast<int>(outcome.size()),
                             outcome.data());
        }
      }
      ImGui::EndTable();
    }
  }
  ImGui::EndChild();
  if (selected == results.rows.end()) {
    ImGui::TextDisabled("Select a check to see its evidence");
    return;
  }

  const auto characteristicId = selected->id;
  const auto &evaluation = selected->evaluation;
  ImGui::SeparatorText("Tolerance result");
  ImGui::TextWrapped("Measured  %s", InspectionValue(evaluation.measured, selected->unit).c_str());
  ImGui::TextWrapped("Signed deviation  %s", InspectionValue(evaluation.signedDeviation, selected->unit, true).c_str());
  ImGui::TextWrapped("Limits  %s to %s", InspectionValue(evaluation.lowerLimit, selected->unit).c_str(),
                     InspectionValue(evaluation.upperLimit, selected->unit).c_str());
  if (evaluation.reason != util::InspectionIndeterminateReason::None) {
    const auto reason = util::InspectionIndeterminateReasonLabel(evaluation.reason);
    ImGui::TextWrapped("%.*s", static_cast<int>(reason.size()), reason.data());
  }
  if (evaluation.differentSourceRevision) ImGui::TextWrapped("The current source revision differs from the baseline.");
  if (selected->measurementStatus) {
    const auto status = util::ReviewMeasurementStatusLabel(*selected->measurementStatus);
    ImGui::TextWrapped("Measurement status  %.*s", static_cast<int>(status.size()), status.data());
  } else if (selected->measurementId) {
    ImGui::TextWrapped("Saved measurement #%u is unavailable.", *selected->measurementId);
  }

  const auto detail = reviewInspectionEvidenceDetailQuery_(characteristicId);
  const auto enqueue = [&](Action action, std::size_t anchor = 0,
                           std::optional<util::ReviewInspectionEvidence> recording = std::nullopt) {
    reviewInspectionEvidenceRequest_ = {.action = action, .characteristicId = characteristicId,
        .anchorIndex = anchor, .recording = std::move(recording)};
  };
  if (detail.measurementId) {
    ImGui::SeparatorText("Saved measurement");
    ImGui::TextWrapped("#%u  %s", *detail.measurementId, detail.measurementName.c_str());
    if (detail.recordedValue) {
      ImGui::TextWrapped("Recorded value  %.12g %s", *detail.recordedValue, detail.recordedUnit.c_str());
    }
    if (!detail.revisions.empty() && ImGui::TreeNode("Source revisions")) {
      for (const auto &revision : detail.revisions)
        ImGui::TextWrapped("%s  ·  SHA-256 %s", revision.sourceKey.c_str(), revision.fingerprint.digest.c_str());
      ImGui::TreePop();
    }
  }
  ImGui::BeginDisabled(reviewInspectionEvidenceRequest_.has_value() || !detail.measurementId);
  if (ImGui::Button("Open saved measurement")) enqueue(Action::OpenMeasurement);
  ImGui::EndDisabled();
  const auto available = std::ranges::count(detail.occurrences, true, &ReviewInspectionEvidenceOccurrence::available);
  unsigned int elementNumber = 0;
  for (const auto &occurrence : detail.occurrences) {
    if (!occurrence.available) {
      ImGui::TextWrapped("%s  ·  Unavailable", occurrence.label.c_str());
      continue;
    }
    ++elementNumber;
    ImGui::TextWrapped("%s", occurrence.label.c_str());
    ImGui::BeginDisabled(reviewInspectionEvidenceRequest_.has_value());
    const auto label = available > 1 ? "Focus model element " + std::to_string(elementNumber) : "Focus model element";
    if (ImGui::Button(label.c_str())) enqueue(Action::FocusOccurrence, occurrence.anchorIndex);
    ImGui::EndDisabled();
  }

  ImGui::SeparatorText("Camera evidence");
  if (detail.link) {
    const auto &link = *detail.link;
    ImGui::TextWrapped("%s / %s", link.robotId.c_str(), link.cameraId.c_str());
    ImGui::TextWrapped("Requested %s time  %lld ns", link.sessionTime ? "session" : "media",
                       static_cast<long long>(link.timeNs));
    if (detail.camera) DrawInspectionCameraEvidence(*detail.camera);
    else ImGui::TextDisabled("Recording unavailable");
    ImGui::BeginDisabled(reviewInspectionEvidenceRequest_.has_value() || !detail.camera ||
                         detail.camera->status != ReviewInspectionCameraStatus::Available || !detail.camera->frame);
    if (ImGui::Button("Open recorded frame")) enqueue(Action::OpenRecording);
    ImGui::EndDisabled();
    InspectionInlineButton("Unlink recording");
    ImGui::BeginDisabled(reviewInspectionEvidenceRequest_.has_value());
    if (ImGui::Button("Unlink recording")) enqueue(Action::UnlinkRecording);
    ImGui::EndDisabled();
  } else {
    ImGui::TextDisabled("No recording linked");
  }

  auto candidate = reviewInspectionEvidenceTile_
      ? std::ranges::find(detail.candidates, *reviewInspectionEvidenceTile_, &ReviewInspectionCameraCandidate::tile)
      : detail.candidates.end();
  if (candidate == detail.candidates.end()) reviewInspectionEvidenceTile_.reset();
  if (!detail.measurementId) return;
  if (detail.candidates.empty()) {
    ImGui::TextWrapped("Pause a recorded frame in Camera player to link it to this measurement.");
    return;
  }
  ImGui::TextUnformatted("Paused camera tile");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo("##InspectionEvidenceCandidate", candidate == detail.candidates.end() ?
                        "Choose a paused camera tile" : candidate->label.c_str())) {
    for (auto option = detail.candidates.begin(); option != detail.candidates.end(); ++option) {
      ImGui::PushID(std::to_string(option->tile).c_str());
      if (ImGui::Selectable((option->label + "###InspectionEvidenceCandidate").c_str(), candidate == option)) {
        candidate = option;
        reviewInspectionEvidenceTile_ = option->tile;
      }
      if (candidate == option) ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  ImGui::BeginDisabled(reviewInspectionEvidenceRequest_.has_value() || candidate == detail.candidates.end());
  if (ImGui::Button("Link recording")) {
    enqueue(Action::LinkRecording, 0, candidate->evidence);
    reviewInspectionEvidenceTile_.reset();
  }
  ImGui::EndDisabled();
}

void GuiManager::openReviewInspectionFileDialog(ReviewInspectionCommand command, std::optional<uint32_t> id) {
  reviewInspectionFileAction_ = command;
  reviewInspectionFileCharacteristic_ = id;
  reviewInspectionFileRequested_ = true;
  reviewInspectionPathInput_ = command == ReviewInspectionCommand::ExportCsv ? "inspection.csv" : "";
  reviewInspectionPathError_.clear();
  reviewInspectionReplaceExisting_ = false;
}

void GuiManager::drawReviewInspectionFileDialog() {
  if (!reviewInspectionFileAction_) {
    if (ImGui::BeginPopupModal(kInspectionFilePopup)) {
      ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }
    return;
  }
  const bool exporting = *reviewInspectionFileAction_ == ReviewInspectionCommand::ExportCsv;
  const char *title = exporting ? "Export inspection CSV###ReviewInspectionFile"
                                : "Attach registered survey###ReviewInspectionFile";
  if (std::exchange(reviewInspectionFileRequested_, false))
    ImGui::OpenPopup(title);
  const float width = std::min(410.0f * ImGui::GetStyle().FontScaleDpi,
                               ImGui::GetMainViewport()->WorkSize.x * 0.9f);
  ImGui::SetNextWindowSize({width, 0.0f}, ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    return;

  ImGui::TextUnformatted(exporting ? "CSV destination" : "Registered survey evidence (.json)");
  if (ImGui::IsWindowAppearing())
    ImGui::SetKeyboardFocusHere();
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::InputText("##InspectionPath", &reviewInspectionPathInput_)) {
    reviewInspectionPathError_.clear();
    reviewInspectionReplaceExisting_ = false;
  }
  if (ImGui::Button("Browse…")) {
    try {
      auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
      const auto path = exporting ? PickNativeInspectionCsvPath(owner) : PickNativeInspectionSurveyPath(owner);
      if (path) {
        reviewInspectionPathInput_ = util::pathToUtf8(*path);
        reviewInspectionPathError_.clear();
        reviewInspectionReplaceExisting_ = false;
      }
    } catch (const std::exception &error) {
      reviewInspectionPathError_ = error.what();
    }
  }
  if (exporting)
    ImGui::Checkbox("Replace existing CSV", &reviewInspectionReplaceExisting_);

  bool close = false;
  ImGui::BeginDisabled(reviewInspectionUiState_.busy || reviewInspectionRequest_ || reviewInspectionPathInput_.empty());
  if (ImGui::Button(exporting ? "Export CSV" : "Attach survey")) {
    try {
      auto path = util::pathFromUtf8(reviewInspectionPathInput_);
      if (exporting && path.extension().empty())
        path += ".csv";
      auto extension = util::pathToUtf8(path.extension());
      for (auto &ch : extension) {
        if (ch >= 'A' && ch <= 'Z')
          ch = static_cast<char>(ch - 'A' + 'a');
      }
      if (extension != (exporting ? ".csv" : ".json"))
        throw std::invalid_argument(exporting ? "Enter a .csv destination." : "Enter a registered .json observation file.");
      reviewInspectionRequest_ = ReviewInspectionRequest{.command = *reviewInspectionFileAction_,
          .characteristicId = reviewInspectionFileCharacteristic_.value_or(0), .path = util::pathToUtf8(path),
          .replaceExisting = exporting && reviewInspectionReplaceExisting_};
      close = true;
    } catch (const std::exception &error) {
      reviewInspectionPathError_ = error.what();
    }
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Cancel") || close || (!ImGui::IsAnyItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
    reviewInspectionFileAction_.reset();
    ImGui::CloseCurrentPopup();
  } else if (!reviewInspectionPathError_.empty()) {
    ImGui::TextWrapped("%s", reviewInspectionPathError_.c_str());
  }
  ImGui::EndPopup();
}

void GuiManager::drawReviewInspectionSheet(const GuiPanelBounds &workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !reviewInspectionVisible_)
    return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto offset = glm::vec2(16.0f * dpi);
  const auto size = glm::min(glm::vec2(480.0f, 660.0f) * dpi, glm::max(workArea.size - 2.0f * offset, glm::vec2(1.0f)));
  ImGui::SetNextWindowPos({workArea.position.x + offset.x, workArea.position.y + offset.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({size.x, size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(reviewInspectionFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin("Inspection sheet", &reviewInspectionVisible_)) {
    ImGui::End();
    return;
  }

  const auto &state = reviewInspectionUiState_;
  const bool busy = state.busy || reviewInspectionRequest_;
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  ImGui::BeginDisabled(busy || reviewInspectionShowDraft_);
  if (ImGui::Button("New characteristic")) {
    reviewInspectionDraft_ = {};
    reviewInspectionShowDraft_ = true;
    reviewInspectionFocusDraft_ = true;
  }
  ImGui::EndDisabled();
  constexpr const char *exportLabel = "Export CSV…";
  const float exportWidth = ImGui::CalcTextSize(exportLabel).x + 2.0f * ImGui::GetStyle().FramePadding.x;
  if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + exportWidth <= right)
    ImGui::SameLine();
  ImGui::BeginDisabled(busy || state.rows.empty());
  if (ImGui::Button(exportLabel))
    openReviewInspectionFileDialog(ReviewInspectionCommand::ExportCsv);
  ImGui::EndDisabled();
  if (!state.statusMessage.empty()) {
    if (state.statusIsError)
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{1.0f, 0.57f, 0.55f, 1.0f});
    ImGui::TextWrapped("%s", state.statusMessage.c_str());
    if (state.statusIsError)
      ImGui::PopStyleColor();
  }

  if (reviewInspectionShowDraft_) {
    drawReviewInspectionRuleDraft();
  } else if (state.rows.empty()) {
    ImGui::TextWrapped("Add a characteristic to compare a saved measurement or a registered survey observation with its tolerance limits.");
  } else {
    const auto *selected = InspectionRow(state.rows, selectedInspectionCharacteristicId_);
    const auto label = [](const ReviewInspectionRow &row) {
      return row.characteristic.name + "  ·  " + std::string(util::InspectionOutcomeLabel(row.evaluation.outcome));
    };
    ImGui::TextUnformatted("Characteristic");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##InspectionCharacteristic", selected ? label(*selected).c_str() : "Choose a characteristic")) {
      for (const auto &row : state.rows) {
        ImGui::PushID(static_cast<int>(row.characteristic.id));
        if (ImGui::Selectable((label(row) + "###InspectionCharacteristic").c_str(), selected == &row)) {
          selected = &row;
          selectedInspectionCharacteristicId_ = row.characteristic.id;
          inspectionMeasurementChoice_ = row.characteristic.measurementId;
        }
        if (selected == &row)
          ImGui::SetItemDefaultFocus();
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    if (selected)
      drawReviewInspectionDetails(*selected);
  }

  drawReviewInspectionFileDialog();
  if (ImGui::BeginPopupModal("Remove characteristic", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    const auto *row = InspectionRow(state.rows, reviewInspectionRemoveId_);
    if (row)
      ImGui::TextWrapped("Remove %s and its recorded observations from this sheet?", row->characteristic.name.c_str());
    ImGui::BeginDisabled(busy || !row);
    const bool remove = ImGui::Button("Remove");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || remove || !row || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
      if (remove && row)
        reviewInspectionRequest_ = ReviewInspectionRequest{.command = ReviewInspectionCommand::RemoveCharacteristic,
            .characteristicId = row->characteristic.id};
      reviewInspectionRemoveId_.reset();
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
  ImGui::End();
}

}  // namespace container::ui
