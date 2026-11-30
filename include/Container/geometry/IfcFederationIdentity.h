#pragma once

#include <charconv>
#include <cstddef>
#include <optional>
#include <string_view>

namespace container::geometry::ifc {

inline constexpr std::string_view kIfcFederationSourcePrefix = "ifc:";

struct IfcFederationIdentity {
  std::string_view sourceKey;
  std::string_view rawSourceId;
};

[[nodiscard]] inline std::optional<IfcFederationIdentity> SplitIfcFederationSourceId(
    std::string_view qualified) noexcept {
  if (!qualified.starts_with(kIfcFederationSourcePrefix)) return std::nullopt;
  qualified.remove_prefix(kIfcFederationSourcePrefix.size());
  const std::size_t delimiter = qualified.find(':');
  if (delimiter == std::string_view::npos) return std::nullopt;
  std::size_t length = 0;
  const auto [last, error] = std::from_chars(qualified.data(), qualified.data() + delimiter, length);
  if (error != std::errc{} || last != qualified.data() + delimiter || length == 0) return std::nullopt;
  qualified.remove_prefix(delimiter + 1);
  if (length >= qualified.size()) return std::nullopt;
  return IfcFederationIdentity{qualified.substr(0, length), qualified.substr(length)};
}

} // namespace container::geometry::ifc
