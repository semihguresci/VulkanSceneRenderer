#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace container::util {

// Canonical text comparison only. This does not resolve CRS aliases or perform
// a coordinate conversion.
[[nodiscard]] inline std::string NormalizeSiteReference(std::string_view reference) {
  std::string normalized;
  bool space = false;
  for (const char c : reference) {
    if (c == ' ' || (c >= '\t' && c <= '\r')) {
      space = true;
      continue;
    }
    if (space && !normalized.empty() && normalized.back() != ':' && c != ':')
      normalized += ' ';
    normalized += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    space = false;
  }
  if (normalized == "UNKNOWN" || normalized == "UNDEFINED" || normalized == "UNSPECIFIED" ||
      normalized == "N/A" || normalized == "NONE" || normalized == "WKT" || normalized == "EPSG")
    return {};
  if (!normalized.starts_with("EPSG ") && !normalized.starts_with("EPSG:"))
    return normalized;

  auto code = std::string_view(normalized).substr(5);
  if (!std::ranges::all_of(code, [](char c) { return c >= '0' && c <= '9'; }))
    return {};
  const auto firstDigit = code.find_first_not_of('0');
  if (firstDigit == std::string_view::npos) return {};
  return "EPSG:" + std::string(code.substr(firstDigit));
}

// The map profile requires the author to declare a projected metre CRS. These
// label checks reject common degree-based references without a CRS catalogue.
[[nodiscard]] inline bool IsSiteMapEpsgLabel(std::string_view canonical) {
  return canonical.starts_with("EPSG:") && canonical.size() > 5 && canonical.size() <= 11 &&
      std::ranges::all_of(canonical.substr(5), [](char c) { return c >= '0' && c <= '9'; }) &&
      canonical != "EPSG:4326" && canonical != "EPSG:4258" &&
      canonical != "EPSG:4269" && canonical != "EPSG:4979";
}

} // namespace container::util
