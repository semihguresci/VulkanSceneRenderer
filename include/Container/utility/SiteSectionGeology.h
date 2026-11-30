#pragma once

#include "Container/utility/SiteGeologyData.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace container::util {

inline constexpr size_t kMaxSiteSectionGeologyIntervals = 32'768;
inline constexpr size_t kMaxSiteSectionGeologySegments = 32'768;

struct SiteSectionGeologyInput {
  std::string layerKey;
  std::shared_ptr<const SiteGeologyData> source;
  std::optional<SiteVerticalConversion> heightConversion;
  bool operator==(const SiteSectionGeologyInput&) const = default;
};

struct SiteSectionGeologyInterval {
  // Index in the source borehole. An empty index denotes missing evidence.
  std::optional<size_t> intervalIndex;
  double fromDepthMetres{}, toDepthMetres{};
  double fromElevationMetres{}, toElevationMetres{};
};

struct SiteSectionGeologyBorehole {
  size_t boreholeIndex{};
  double stationMetres{}, lateralOffsetMetres{}, collarElevationMetres{};
  std::vector<SiteSectionGeologyInterval> intervals;
};

struct SiteSectionGeologySegment {
  size_t triangleIndex{};
  double fromStationMetres{}, toStationMetres{};
  double fromElevationMetres{}, toElevationMetres{};
};

struct SiteSectionGeologySurface {
  size_t surfaceIndex{};
  std::vector<SiteSectionGeologySegment> segments;
};

struct SiteSectionGeologyDataset {
  SiteSectionGeologyInput input;
  std::string diagnostic;
  std::vector<SiteSectionGeologyBorehole> boreholes;
  std::vector<SiteSectionGeologySurface> surfaces;
};

struct SiteSectionGeologyResult {
  double lengthMetres{}, halfWidthMetres{};
  std::vector<SiteSectionGeologyDataset> datasets;
};

// Vertical logs within the closed A–B corridor are projected independently.
// Positive lateral offset is to the left looking from A to B. Supplied mesh
// faces are cut by the centre section plane and clipped to [A, B]. Heights
// are in the qualified site datum. Width only changes which collars appear.
[[nodiscard]] SiteSectionGeologyResult BuildSiteSectionGeology(
    const SiteFrame& frame, const SiteSection& section, std::span<const SiteSectionGeologyInput> inputs,
    std::stop_token stop = {});

} // namespace container::util
