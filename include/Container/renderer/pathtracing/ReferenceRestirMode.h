#pragma once

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string_view>

namespace container::renderer {

enum class ReferenceRestirMode : uint32_t { Off, Candidates, Temporal, Spatiotemporal };

constexpr std::string_view referenceRestirModeName(ReferenceRestirMode mode) {
  switch (mode) {
    case ReferenceRestirMode::Off: return "off";
    case ReferenceRestirMode::Candidates: return "candidates";
    case ReferenceRestirMode::Temporal: return "temporal";
    case ReferenceRestirMode::Spatiotemporal: return "spatiotemporal";
  }
  return "off";
}

constexpr std::optional<ReferenceRestirMode> parseReferenceRestirMode(std::string_view name) {
  for (const auto mode : {ReferenceRestirMode::Off, ReferenceRestirMode::Candidates,
                          ReferenceRestirMode::Temporal, ReferenceRestirMode::Spatiotemporal})
    if (name == referenceRestirModeName(mode)) return mode;
  return std::nullopt;
}

} // namespace container::renderer
