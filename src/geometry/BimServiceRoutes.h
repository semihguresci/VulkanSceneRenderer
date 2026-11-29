#pragma once

#include "Container/geometry/DotBimLoader.h"

#include <algorithm>
#include <string_view>

namespace container::geometry::detail {

inline bool serviceRouteTokenEquals(std::string_view text, std::string_view token) {
  const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; };
  return std::ranges::equal(text, token, [&](char a, char b) { return lower(a) == lower(b); });
}

inline dotbim::ServiceRouteDiscipline serviceRouteDiscipline(std::string_view ifcClass) {
  using enum dotbim::ServiceRouteDiscipline;
  const auto is = [&](std::string_view token) { return serviceRouteTokenEquals(ifcClass, token); };
  if (is("IfcPipeSegment") || is("IfcPipeFitting"))
    return Plumbing;
  if (is("IfcCableSegment") || is("IfcCableFitting") ||
      is("IfcCableCarrierSegment") || is("IfcCableCarrierFitting"))
    return Electrical;
  return None;
}

} // namespace container::geometry::detail
