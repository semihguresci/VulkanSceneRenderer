#pragma once

#include <string_view>

namespace container::renderer {

enum class BimServiceRouteProjection { SourceElevation, ProjectedPlan };

struct BimServiceRouteOverlaySettings {
  bool enabled{false};
  bool plumbing{true};
  bool electrical{true};
  BimServiceRouteProjection projection{BimServiceRouteProjection::SourceElevation};

  bool operator==(const BimServiceRouteOverlaySettings &) const = default;
};

[[nodiscard]] constexpr std::string_view bimServiceRouteProjectionName(
    BimServiceRouteProjection projection) noexcept {
  return projection == BimServiceRouteProjection::ProjectedPlan
             ? "projected-plan" : "source-elevation";
}

} // namespace container::renderer
