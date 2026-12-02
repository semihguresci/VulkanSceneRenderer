#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <nlohmann/json_fwd.hpp>

namespace container::util::detail {

[[nodiscard]] nlohmann::json WriteSiteNeuralCapture(const SiteNeuralCapture& capture);
[[nodiscard]] SiteNeuralCapture ReadSiteNeuralCapture(const nlohmann::json& value, bool workspace,
                                                      bool allowPlacement = false);

} // namespace container::util::detail
