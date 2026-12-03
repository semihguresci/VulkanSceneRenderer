#pragma once

#include "Container/utility/A2uiSurface.h"
#include "Container/utility/AssistantLightEdit.h"

namespace container::ui::assistant {

using LightIntensityTool = std::function<LightIntensityView(const LightIntensityAction&)>;

class LightEditPanel {
public:
  void draw(const LightIntensityTool& tool);
  void close(const LightIntensityTool& tool);

private:
  void project(const LightIntensityView& view);
  [[nodiscard]] std::string draft() const;

  a2ui::SurfaceStore surfaces_{a2ui::SurfaceProfile::LocalLightEdit};
  nlohmann::json components_;
  std::optional<LightIntensityContext> selected_;
  std::optional<std::uint64_t> proposalId_;
  bool opened_{};
};

} // namespace container::ui::assistant
