#pragma once

#include "Container/renderer/lighting/LightEditTypes.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace container::ui::assistant {

inline constexpr float kMinLightIntensity = renderer::kMinEditableLightIntensity;
inline constexpr float kMaxLightIntensity = renderer::kMaxEditableLightIntensity;

enum class LightIntensityUnit { RendererIntensity, PhotometricMultiplier };
[[nodiscard]] std::string_view lightIntensityUnitLabel(LightIntensityUnit unit) noexcept;

struct LightIntensitySceneRevision {
  uint64_t graph{}, geometry{}, material{}, bim{};
  bool operator==(const LightIntensitySceneRevision&) const = default;
};

struct LightIntensityContext {
  renderer::LightEditTarget target;
  LightIntensitySceneRevision sceneRevision;
  uint64_t selectionRevision{};
  float intensity{};
  std::string lightLabel;
  LightIntensityUnit unit{LightIntensityUnit::RendererIntensity};
};

[[nodiscard]] std::optional<LightIntensityContext> captureLightIntensityContext(
    const renderer::LightEditSnapshot& selected, LightIntensitySceneRevision sceneRevision,
    uint64_t selectionRevision);

struct LightIntensityProposal {
  uint64_t id{};
  LightIntensityContext before;
  float intensityAfter{};
};

enum class LightIntensityProposalStatus {
  Idle, Pending, Invalid, Rejected, Stale, Queued, Applying, Applied, Failed
};

enum class LightIntensityActionKind { Inspect, Preview, Revise, Apply, Reject, Close };

struct LightIntensityAction {
  LightIntensityActionKind kind{LightIntensityActionKind::Inspect};
  uint64_t proposalId{};
  double intensity{};
};

struct LightIntensityView {
  std::optional<LightIntensityContext> selected;
  std::optional<LightIntensityProposal> proposal;
  LightIntensityProposalStatus status{LightIntensityProposalStatus::Idle};
};

// The editor owner supplies authoritative selection and revision snapshots.
// Neither preview nor revision touches the light or its history.
class LightIntensityProposalController {
 public:
  using Commit = std::function<bool(const renderer::LightEditRequest&)>;

  LightIntensityProposalController() = default;
  LightIntensityProposalController(const LightIntensityProposalController&) = delete;
  LightIntensityProposalController& operator=(const LightIntensityProposalController&) = delete;

  [[nodiscard]] bool propose(const LightIntensityContext& captured, double intensity);
  [[nodiscard]] bool revise(uint64_t id, double intensity);
  void revalidate(const std::optional<LightIntensityContext>& current) noexcept;
  [[nodiscard]] bool reject(uint64_t id) noexcept;
  void close() noexcept;

  // Use when the panel and editor command drain run at different frame phases.
  [[nodiscard]] bool queueApply(uint64_t id) noexcept;
  [[nodiscard]] bool apply(uint64_t id, const std::optional<LightIntensityContext>& current,
                           const Commit& commit);

  [[nodiscard]] const std::optional<LightIntensityProposal>& pending() const noexcept { return pending_; }
  [[nodiscard]] LightIntensityProposalStatus status() const noexcept { return status_; }

 private:
  [[nodiscard]] bool hasProposal(uint64_t id) const noexcept;

  std::optional<LightIntensityProposal> pending_;
  LightIntensityProposalStatus status_{LightIntensityProposalStatus::Idle};
  uint64_t lastId_{};
};

} // namespace container::ui::assistant
