#pragma once

#include "Container/utility/A2uiSurface.h"

namespace container::ui::a2ui {

inline constexpr std::string_view kGpuTimingSurfaceId = "gpu-pass-timing";

// Projects owner-thread renderer tool results into the same validated A2UI
// store used for offline replay. Toolkit controls only dispatch tool calls.
class GpuTimingSurface {
public:
  GpuTimingSurface();

  void setTimers(const nlohmann::json& receipt);
  void setMeasurement(const nlohmann::json& receipt);
  void setUnavailable(std::string_view reason);
  void syncSelection();

  [[nodiscard]] std::string selectedTimer() const;
  [[nodiscard]] std::optional<std::uint32_t> measurementId() const noexcept { return measurementId_; }
  [[nodiscard]] bool running() const noexcept { return running_; }
  [[nodiscard]] SurfaceStore& surfaces() noexcept { return surfaces_; }
  [[nodiscard]] const SurfaceStore& surfaces() const noexcept { return surfaces_; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return surfaces_.generation(); }

private:
  void publish();
  void clearMeasurement();
  [[nodiscard]] const nlohmann::json& currentModel() const;

  SurfaceStore surfaces_;
  std::vector<std::string> timers_;
  std::size_t page_{};
  std::string selectedTimer_, source_, unavailableReason_;
  nlohmann::json context_, measurement_;
  std::optional<std::uint32_t> measurementId_;
  bool running_{};
};

} // namespace container::ui::a2ui
