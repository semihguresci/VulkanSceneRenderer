#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string_view>

namespace container::renderer {

[[nodiscard]] std::string_view rendererBuildRevision();
[[nodiscard]] nlohmann::json rendererBuildMetadata();

} // namespace container::renderer
