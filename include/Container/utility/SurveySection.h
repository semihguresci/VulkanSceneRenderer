#pragma once

#include "Container/geometry/TerrainSection.h"
#include "Container/utility/SurveyDeviation.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

namespace container::util {

inline constexpr size_t kMaxSurveySectionPlotPoints = 8192;
inline constexpr size_t kMaxSurveySectionStationBins = 128;

struct SurveySectionObservation {
  uint32_t sampleIndex{};
  SitePoint projectMetres{};
  double stationMetres{}, elevationMetres{}, lateralOffsetMetres{};
  // These fields describe the terrain on the centreline at stationMetres.
  std::optional<double> terrainElevationMetres, terrainResidualMetres;
};

struct SurveySectionResult {
  std::shared_ptr<const SurveyCloud> cloud;
  SurveyRegistration registration;
  std::shared_ptr<const SurveyDeviationResult> deviation;
  SitePoint startProjectMetres{}, endProjectMetres{};
  double lengthMetres{}, halfWidthMetres{};
  bool terrainResidualQualified{};
  // Original scan order. The sample index also addresses the immutable cloud
  // and optional deviation samples, retaining their raw XYZ and IFC witnesses.
  std::vector<SurveySectionObservation> observations;
  std::vector<uint32_t> plotObservationIndices;
  // Sample only rows with an IFC candidate for the independently visible layer.
  std::vector<uint32_t> plotDeviationObservationIndices;
  // Equal-width bins over the entire section, using all accepted observations.
  // The terminal bin includes the section's end. Zero means no survey evidence.
  std::vector<uint32_t> stationCounts;
};

// A–B is a finite closed rectangle in plan. Station is measured from A and
// lateral offset is positive on the left when looking toward B. Elevation
// uses the site frame; terrain residual is measured project Y minus the
// qualified centreline terrain's project Y at the projected station.
[[nodiscard]] SurveySectionResult BuildSurveySection(std::shared_ptr<const SurveyCloud> cloud,
    const SurveyRegistration& registration, std::shared_ptr<const SurveyDeviationResult> deviation,
    const SiteFrame& frame, const SiteSection& section, std::span<const geometry::TerrainSectionSegment> terrain,
    bool terrainResidualQualified, std::stop_token stop = {});

} // namespace container::util
