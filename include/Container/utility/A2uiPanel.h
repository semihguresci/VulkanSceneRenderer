#pragma once

#include "Container/utility/A2uiSurface.h"

#include <cstdint>
#include <functional>

namespace container::ui::a2ui {

// Draw inside the host panel. Activations run after rendering the surface tree.
void drawSurfaces(SurfaceStore& store, uint64_t generation, const std::function<void(Action)>& onAction);

} // namespace container::ui::a2ui
