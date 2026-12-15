#pragma once

#include "Container/utility/BimCoordination.h"

#include <nlohmann/json_fwd.hpp>

#include <span>
#include <vector>

namespace container::util::coordination_json {

// Review and federation documents use the same schema and validate semantics
// alongside their other records on load and before writing.
[[nodiscard]] std::vector<BimCoordinationCheck> read(const nlohmann::json& rows);
[[nodiscard]] nlohmann::json write(std::span<const BimCoordinationCheck> checks);

} // namespace container::util::coordination_json
