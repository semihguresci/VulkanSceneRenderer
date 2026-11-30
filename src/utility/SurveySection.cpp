#include "Container/utility/SurveySection.h"

#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace container::util {
namespace {

using geometry::TerrainSectionSegment;

std::optional<double> GroundHeight(std::span<const TerrainSectionSegment> terrain, double station) {
  const auto segment = std::ranges::lower_bound(terrain, station, {}, &TerrainSectionSegment::toStationMetres);
  if (segment == terrain.end() || station < segment->fromStationMetres) return std::nullopt;
  const double fraction = (station - segment->fromStationMetres) /
      (segment->toStationMetres - segment->fromStationMetres);
  return std::lerp(segment->fromProjectHeightMetres, segment->toProjectHeightMetres, fraction);
}

void ValidateTerrain(std::span<const TerrainSectionSegment> terrain) {
  if (!std::ranges::is_sorted(terrain, {}, &TerrainSectionSegment::toStationMetres) ||
      !std::ranges::all_of(terrain, [](const auto& segment) {
        return std::isfinite(segment.fromStationMetres) && std::isfinite(segment.toStationMetres) &&
            segment.fromStationMetres < segment.toStationMetres &&
            std::isfinite(segment.fromProjectHeightMetres) && std::isfinite(segment.toProjectHeightMetres);
      })) {
    throw std::invalid_argument("Survey section needs finite terrain segments in station order.");
  }
}

} // namespace

SurveySectionResult BuildSurveySection(std::shared_ptr<const SurveyCloud> cloud,
    const SurveyRegistration& registration, std::shared_ptr<const SurveyDeviationResult> deviation,
    const SiteFrame& frame, const SiteSection& section, std::span<const TerrainSectionSegment> terrain,
    bool terrainResidualQualified, std::stop_token stop) {
  checkModelImportCancellation(stop);
  const bool aligned = registration.method == SurveyRegistrationMethod::Manual ||
      registration.method == SurveyRegistrationMethod::LandmarkFit;
  if (!cloud || cloud->samples.empty() || cloud->samples.size() > kMaxSurveySamples || !aligned ||
      cloud->samples.front().xyz != registration.origin || cloud->fingerprint != registration.surveyFingerprint ||
      !IsRigidSiteTransform(registration.projectFromRebasedMetres)) {
    throw std::invalid_argument("Survey section needs the original survey and its accepted rigid registration.");
  }
  if (deviation && deviation->samples.size() != cloud->samples.size()) {
    throw std::invalid_argument("Survey deviation evidence does not match the registered scan.");
  }
  if (!std::isfinite(section.surveyHalfWidthMetres) || section.surveyHalfWidthMetres < 0.0) {
    throw std::invalid_argument("Survey section corridor half-width must be finite and nonnegative.");
  }
  if (terrainResidualQualified) ValidateTerrain(terrain);

  const double siteHeightOrigin = frame.originMetres[2];
  const auto projectEndpoint = [&](const std::array<double, 2>& en) {
    return ProjectCoordinates(frame, {en[0], en[1], siteHeightOrigin});
  };
  const auto start = projectEndpoint(section.startEastNorthMetres);
  const auto end = projectEndpoint(section.endEastNorthMetres);
  const double dx = end[0] - start[0], dz = end[2] - start[2];
  const double length = std::hypot(dx, dz);
  if (!std::isfinite(length) || length < 1e-6) {
    throw std::invalid_argument("Survey section needs distinct endpoints and a finite length.");
  }

  // Scale the direction before taking its squared length. The dot product at B
  // uses those same operands, so it reaches the closed end without a separate
  // tolerance or a potentially overflowing length squared in project metres.
  const double scale = (std::max)(std::abs(dx), std::abs(dz));
  const double scaledX = dx / scale, scaledZ = dz / scale;
  const double scaledLengthSquared = std::fma(scaledX, scaledX, scaledZ * scaledZ);
  const double scaledLength = length / scale;
  constexpr double nominalBinLength = 0.25;
  const auto bins = static_cast<size_t>(std::clamp(std::ceil(length / nominalBinLength),
      1.0, static_cast<double>(kMaxSurveySectionStationBins)));

  SurveySectionResult result{.cloud = std::move(cloud), .registration = registration,
      .deviation = std::move(deviation), .startProjectMetres = start, .endProjectMetres = end,
      .lengthMetres = length, .halfWidthMetres = section.surveyHalfWidthMetres,
      .terrainResidualQualified = terrainResidualQualified};
  result.stationCounts.resize(bins);
  result.observations.reserve((std::min)(result.cloud->samples.size(), kMaxSurveySectionPlotPoints));
  std::vector<uint32_t> matchedObservations;
  for (uint32_t index = 0; index < result.cloud->samples.size(); ++index) {
    if ((index & 4095u) == 0) checkModelImportCancellation(stop);
    const auto project = SurveyProjectPoint(registration, result.cloud->samples[index].xyz);
    if (result.deviation && result.deviation->samples[index].projectMetres != project) {
      throw std::invalid_argument("Survey deviation evidence uses a different survey pose.");
    }

    const double x = project[0] - start[0], z = project[2] - start[2];
    const double dot = std::fma(scaledX, x / scale, scaledZ * (z / scale));
    if (!std::isfinite(dot) || dot < 0.0 || dot > scaledLengthSquared) continue;
    const double lateral = x == dx && z == dz ? 0.0 : (scaledZ * x - scaledX * z) / scaledLength;
    if (!std::isfinite(lateral) || std::abs(lateral) > result.halfWidthMetres) continue;

    const double fraction = dot / scaledLengthSquared;
    SurveySectionObservation observation{.sampleIndex = index, .projectMetres = project,
        .stationMetres = fraction * length, .elevationMetres = project[1] + siteHeightOrigin,
        .lateralOffsetMetres = lateral};
    if (!std::isfinite(observation.elevationMetres)) {
      throw std::invalid_argument("Measured elevation exceeds the finite site reference range.");
    }
    if (terrainResidualQualified) {
      if (const auto ground = GroundHeight(terrain, observation.stationMetres)) {
        const double elevation = *ground + siteHeightOrigin;
        const double residual = project[1] - *ground;
        if (!std::isfinite(elevation) || !std::isfinite(residual)) {
          throw std::invalid_argument("Terrain comparison exceeds the finite site reference range.");
        }
        observation.terrainElevationMetres = elevation;
        observation.terrainResidualMetres = residual;
      }
    }
    ++result.stationCounts[(std::min)(bins - 1, static_cast<size_t>(fraction * static_cast<double>(bins)))];
    if (result.deviation && result.deviation->samples[index].match)
      matchedObservations.push_back(static_cast<uint32_t>(result.observations.size()));
    result.observations.push_back(std::move(observation));
  }
  result.plotObservationIndices = SurveyDisplayIndices(result.observations.size(), kMaxSurveySectionPlotPoints);
  if (matchedObservations.size() <= kMaxSurveySectionPlotPoints) {
    result.plotDeviationObservationIndices = std::move(matchedObservations);
  } else {
    result.plotDeviationObservationIndices = SurveyDisplayIndices(matchedObservations.size(), kMaxSurveySectionPlotPoints);
    for (auto& index : result.plotDeviationObservationIndices) index = matchedObservations[index];
  }
  checkModelImportCancellation(stop);
  return result;
}

} // namespace container::util
