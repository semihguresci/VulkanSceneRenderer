#pragma once

// Included only in private Release test copies of the editor translation units.
#include "Container/utility/GuiManager.h"

#include <nlohmann/json.hpp>
#include <optional>

namespace review_project_test {

inline std::optional<container::ui::ReviewRecoveryRequest> recoveryRequest;

} // namespace review_project_test
