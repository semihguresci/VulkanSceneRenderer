#include "Container/utility/AssistantLightEdit.h"

#include <cmath>
#include <limits>
#include <utility>

namespace container::ui::assistant {
namespace {

using renderer::EditableLightSource;
using renderer::EditableLightType;
using Status = LightIntensityProposalStatus;

constexpr std::size_t kMaxLightLabelBytes = 512;

bool validTarget(const renderer::LightEditTarget& target) noexcept {
  return target.ownerIdentity && target.assetIdentity && target.graphIdentity &&
      target.incarnation && target.revision && target.revision != std::numeric_limits<uint64_t>::max() &&
      target.id.type <= EditableLightType::Area && target.id.source <= EditableLightSource::Manual &&
      renderer::isValidEditableLightId(target.id);
}

bool validContext(const LightIntensityContext& context) noexcept {
  return validTarget(context.target) && std::isfinite(context.intensity) && context.intensity >= 0.0f &&
      context.lightLabel.size() <= kMaxLightLabelBytes && context.lightLabel.find('\0') == std::string::npos &&
      (context.unit == LightIntensityUnit::RendererIntensity || context.unit == LightIntensityUnit::PhotometricMultiplier);
}

std::string boundedLabel(std::string_view label) {
  if (label.empty()) return "Selected light";
  if (label.size() <= kMaxLightLabelBytes) return std::string(label);
  auto end = kMaxLightLabelBytes - 3;
  while (end && (static_cast<unsigned char>(label[end]) & 0xC0) == 0x80) --end;
  return std::string(label.substr(0, end)) + "...";
}

std::optional<float> proposedValue(double intensity, float before) noexcept {
  if (!std::isfinite(intensity) || intensity < kMinLightIntensity || intensity > kMaxLightIntensity)
    return std::nullopt;
  const auto rounded = static_cast<float>(intensity);
  if (rounded == before) return std::nullopt;
  return rounded == 0.0f ? 0.0f : rounded;
}

bool sameContext(const LightIntensityContext& before, const LightIntensityContext& current) noexcept {
  return validContext(current) && current.target == before.target && current.sceneRevision == before.sceneRevision &&
      current.selectionRevision == before.selectionRevision && current.intensity == before.intensity &&
      current.unit == before.unit;
}

} // namespace

std::string_view lightIntensityUnitLabel(LightIntensityUnit unit) noexcept {
  return unit == LightIntensityUnit::PhotometricMultiplier ? "multiplier" : "renderer units";
}

std::optional<LightIntensityContext> captureLightIntensityContext(
    const renderer::LightEditSnapshot& selected, LightIntensitySceneRevision sceneRevision,
    uint64_t selectionRevision) {
  const auto& light = selected.light;
  if (!selected.available || !light.selected || !light.editable || selected.target.id != light.id ||
      selected.target.id.type != light.type || selected.target.id.source != light.source ||
      light.label.find('\0') != std::string::npos)
    return std::nullopt;
  LightIntensityContext result{
      .target = selected.target,
      .sceneRevision = sceneRevision,
      .selectionRevision = selectionRevision,
      .intensity = light.intensity,
      .lightLabel = boundedLabel(light.label),
      .unit = light.iesProfileAddress ? LightIntensityUnit::PhotometricMultiplier : LightIntensityUnit::RendererIntensity,
  };
  if (!validContext(result)) return std::nullopt;
  return result;
}

bool LightIntensityProposalController::hasProposal(uint64_t id) const noexcept {
  return pending_ && pending_->id == id;
}

bool LightIntensityProposalController::propose(const LightIntensityContext& captured, double intensity) {
  if (pending_ || status_ == Status::Applying) return false;
  const auto after = proposedValue(intensity, captured.intensity);
  if (!after || !validContext(captured) || lastId_ == std::numeric_limits<uint64_t>::max()) {
    status_ = Status::Invalid;
    return false;
  }
  pending_ = LightIntensityProposal{lastId_ + 1, captured, *after};
  ++lastId_;
  status_ = Status::Pending;
  return true;
}

bool LightIntensityProposalController::revise(uint64_t id, double intensity) {
  if (!hasProposal(id) || (status_ != Status::Pending && status_ != Status::Invalid)) return false;
  const auto after = proposedValue(intensity, pending_->before.intensity);
  if (!after) {
    status_ = Status::Invalid;
    return false;
  }
  if (status_ == Status::Pending && *after == pending_->intensityAfter) return true;
  if (lastId_ == std::numeric_limits<uint64_t>::max()) {
    status_ = Status::Invalid;
    return false;
  }
  pending_->id = ++lastId_;
  pending_->intensityAfter = *after;
  status_ = Status::Pending;
  return true;
}

void LightIntensityProposalController::revalidate(const std::optional<LightIntensityContext>& current) noexcept {
  if (pending_ && (!current || !sameContext(pending_->before, *current))) {
    pending_.reset();
    status_ = Status::Stale;
  }
}

bool LightIntensityProposalController::reject(uint64_t id) noexcept {
  if (!hasProposal(id)) return false;
  pending_.reset();
  status_ = Status::Rejected;
  return true;
}

void LightIntensityProposalController::close() noexcept {
  if (status_ == Status::Applying) return;
  pending_.reset();
  status_ = Status::Idle;
}

bool LightIntensityProposalController::queueApply(uint64_t id) noexcept {
  if (!hasProposal(id) || status_ != Status::Pending) return false;
  status_ = Status::Queued;
  return true;
}

bool LightIntensityProposalController::apply(uint64_t id, const std::optional<LightIntensityContext>& current,
                                             const Commit& commit) {
  if (!hasProposal(id) || (status_ != Status::Pending && status_ != Status::Queued)) return false;
  revalidate(current);
  if (!pending_) return false;

  renderer::LightEditRequest request{
      .target = pending_->before.target,
      .phase = renderer::LightEditPhase::Commit,
      .gesture = 0,
      .patch = {
          .fields = renderer::LightEditFieldBit(renderer::LightEditField::Intensity),
          .values = {.intensity = pending_->intensityAfter},
      },
  };
  pending_.reset();
  status_ = Status::Applying;
  try {
    if (commit && commit(request)) {
      status_ = Status::Applied;
      return true;
    }
  } catch (...) {
    status_ = Status::Failed;
    return false;
  }
  status_ = Status::Failed;
  return false;
}

} // namespace container::ui::assistant
