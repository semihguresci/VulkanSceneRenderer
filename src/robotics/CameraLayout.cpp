#include "Container/robotics/CameraLayout.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_set>
#include <variant>

namespace container::robotics {
namespace {

bool finite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool withinRange(double depth, const SensorCameraSettings& settings) {
  return depth >= settings.nearMeters && depth <= settings.farMeters;
}

double depthTolerance(double depth) {
  return std::max(0.0001, depth * 0.00002);
}

double radicalInverseBaseTwo(size_t value) {
  double result = 0.0;
  for (double place = 0.5; value != 0; place *= 0.5, value >>= 1)
    if ((value & 1u) != 0) result += place;
  return result;
}

struct CameraFrame {
  glm::dvec3 origin;
  glm::dvec3 right;
  glm::dvec3 up;
  glm::dvec3 forward;

  glm::dvec3 viewDirection(glm::dvec3 direction) const {
    return {glm::dot(direction, right), glm::dot(direction, up), glm::dot(direction, forward)};
  }

  glm::dvec3 worldPoint(glm::dvec3 point) const {
    return origin + right * point.x + up * point.y + forward * point.z;
  }
};

CameraFrame cameraFrame(const SensorCameraFrame& frame) {
  const auto& transform = frame.worldFromCamera;
  return {glm::dvec3(transform[3]), glm::dvec3(transform[0]), glm::dvec3(transform[1]), -glm::dvec3(transform[2])};
}

// Project two unit tangent directions through the pinhole Jacobian. Its
// smallest singular value is the resolution in the least-resolved direction.
double minimumSurfaceDensity(glm::dvec3 point, glm::dvec3 normal,
                             const SensorCameraSettings& settings) {
  const auto axis = std::abs(normal.z) < 0.9 ? glm::dvec3(0, 0, 1) : glm::dvec3(0, 1, 0);
  const auto u = glm::normalize(glm::cross(axis, normal));
  const auto v = glm::cross(normal, u);
  const auto project = [&](glm::dvec3 tangent) {
    return glm::dvec2(settings.fx * (tangent.x - point.x / point.z * tangent.z) / point.z,
                      settings.fy * (tangent.y - point.y / point.z * tangent.z) / point.z);
  };
  const auto a = project(u);
  const auto b = project(v);
  const double aa = glm::dot(a, a);
  const double bb = glm::dot(b, b);
  const double ab = glm::dot(a, b);
  const double largest = std::sqrt(0.5 * (aa + bb + std::hypot(aa - bb, 2.0 * ab)));
  return largest > 0.0 ? std::abs(a.x * b.y - a.y * b.x) / largest : 0.0;
}

struct ProjectedSample {
  glm::dvec3 ray;
  double depth;
  size_t pixelIndex;
};

std::variant<ProjectedSample, CameraLayoutSampleState> projectSample(
    const CameraLayoutSurfaceSample& sample, const CameraFrame& camera, const SensorCameraSettings& preview,
    const SensorCameraSettings& authored, double minimumPixelsPerMetre) {
  using State = CameraLayoutSampleState;
  const auto point = camera.viewDirection(sample.position - camera.origin);
  const auto normal = camera.viewDirection(sample.unitNormal);
  if (!finite(point) || !finite(normal) || std::abs(glm::dot(normal, normal) - 1.0) > 1e-6)
    return State::Unknown;
  if (!withinRange(point.z, authored)) return State::OutsideRange;
  const auto project = [&](const SensorCameraSettings& settings) {
    return glm::dvec2(settings.cx + settings.fx * point.x / point.z,
                      settings.cy - settings.fy * point.y / point.z);
  };
  const auto withinImage = [](glm::dvec2 pixel, const SensorCameraSettings& settings) {
    return pixel.x >= 0.0 && pixel.y >= 0.0 && pixel.x < settings.width && pixel.y < settings.height;
  };
  const auto pixel = project(preview);
  if (!withinImage(pixel, preview) || !withinImage(project(authored), authored)) return State::OutOfFrame;

  const auto density = minimumSurfaceDensity(point, normal, authored);
  if (!std::isfinite(density)) return State::Unknown;
  if (density <= 0.0 || density < minimumPixelsPerMetre) return State::LowDensity;

  const auto column = static_cast<uint32_t>(pixel.x);
  const auto row = static_cast<uint32_t>(pixel.y);
  const glm::dvec3 ray((column + 0.5 - preview.cx) / preview.fx,
                       (preview.cy - row - 0.5) / preview.fy, 1.0);
  const auto denominator = glm::dot(ray, normal);
  if (std::abs(denominator) < 1e-12) return State::Unknown;
  // Raster depth is measured at the pixel centre. Reproject onto the sample
  // plane to avoid declaring disagreements on foreshortened surfaces.
  const auto expectedDepth = glm::dot(point, normal) / denominator;
  if (!withinRange(expectedDepth, preview)) return State::Unknown;
  return ProjectedSample{ray, expectedDepth, size_t(row) * preview.width + column};
}

CameraLayoutSampleState evaluateSample(
    const CameraLayoutSurfaceSample& sample, const CameraFrame& camera, const SensorCameraSettings& preview,
    const SensorCameraSettings& authored, std::span<const float> axialDepth,
    std::span<const uint32_t> instanceIds, uint32_t instanceId, double minimumPixelsPerMetre,
    const CameraPlacementTerrainQuery& query, CameraLayoutCameraEvidence& result) {
  using State = CameraLayoutSampleState;
  const auto projection = projectSample(sample, camera, preview, authored, minimumPixelsPerMetre);
  if (const auto* failure = std::get_if<State>(&projection)) return *failure;
  const auto& projected = std::get<ProjectedSample>(projection);
  const double depth = axialDepth[projected.pixelIndex];
  if (!std::isfinite(depth) || depth < 0.0) return State::Unknown;

  const auto tolerance = depthTolerance(projected.depth);
  const bool modelOccludes = depth > 0.0 && depth + tolerance < projected.depth;
  const bool matchesRenderedSurface = instanceIds[projected.pixelIndex] == instanceId && depth > 0.0 &&
                                      std::abs(depth - projected.depth) <= tolerance;
  const bool predictsModelVisibility = !modelOccludes;
  result.predictedVisible += predictsModelVisibility;
  result.renderedVisible += matchesRenderedSurface;
  result.disagreements += predictsModelVisibility != matchesRenderedSurface;
  if (modelOccludes) return State::Occluded;

  if (query) {
    const auto terrain = query(camera.origin, camera.worldPoint(projected.ray * projected.depth));
    if (terrain.obstruction) {
      const auto terrainDepth = glm::dot(terrain.obstruction->worldMetres - camera.origin, camera.forward);
      if (withinRange(terrainDepth, preview) && terrainDepth + tolerance < projected.depth)
        return State::Occluded;
    }
    if (terrain.missingElevation) return State::Unknown;
  }
  return matchesRenderedSurface ? State::Covered : State::Disagrees;
}

CameraLayoutSampleState evaluateRaycastSample(
    const CameraLayoutSurfaceSample& sample, const CameraFrame& camera, const SensorCameraSettings& settings,
    std::string_view targetEntityId, double minimumPixelsPerMetre, const LidarCast& cast) {
  using State = CameraLayoutSampleState;
  const auto projection = projectSample(sample, camera, settings, settings, minimumPixelsPerMetre);
  if (const auto* failure = std::get_if<State>(&projection)) return *failure;
  const auto& projected = std::get<ProjectedSample>(projection);
  const auto from = camera.worldPoint(projected.ray * settings.nearMeters);
  const auto to = camera.worldPoint(projected.ray * settings.farMeters);
  const auto hit = cast(from, to - from);
  if (!hit) return State::Unknown;
  if (!std::isfinite(hit->fraction) || hit->fraction < 0.0 || hit->fraction > 1.0)
    throw std::invalid_argument("Camera layout raycast must return a fraction in [0, 1]");

  const double depth = std::lerp(settings.nearMeters, settings.farMeters, hit->fraction);
  const double tolerance = depthTolerance(projected.depth);
  if (depth + tolerance < projected.depth) return State::Occluded;
  if (hit->entityId == targetEntityId && std::abs(depth - projected.depth) <= tolerance)
    return State::Covered;
  // Pixel-centre discretization can leave the projected triangle at a
  // silhouette. A farther hit or a depth tie provides no evidence of a match.
  return State::Unknown;
}

void validateLayout(std::span<const CameraLayoutTarget> targets,
                    std::span<const CameraLayoutCameraEvidence> evidence,
                    std::span<const CameraPlacementCandidate> candidates) {
  if (targets.size() > kCameraPlacementMaxTargets || candidates.size() > kCameraPlacementMaxCandidates ||
      evidence.size() != candidates.size() * targets.size())
    throw std::invalid_argument("Camera layout evidence must match the candidate and target counts");
  std::unordered_set<uint32_t> ids;
  for (const auto& target : targets) {
    if (!isCameraPlacementTargetRequirementValid(target.requirement) ||
        !ids.insert(target.requirement.instanceId).second || target.sampleCount > kCameraLayoutSamplesPerTarget)
      throw std::invalid_argument("Camera layout requires valid, unique targets and bounded surface sample counts");
  }
  for (size_t candidate = 0; candidate < candidates.size(); ++candidate) {
    if (!finite(glm::dvec3(candidates[candidate].frame.worldFromCamera[3])))
      throw std::invalid_argument("Camera layout requires finite mount locations");
    for (size_t target = 0; target < targets.size(); ++target) {
      const auto count = evidence[candidate * targets.size() + target].samples.size();
      if (count != targets[target].sampleCount && (candidates[candidate].includedInLayout || count != 0))
        throw std::invalid_argument("Camera layout evidence must use the same surface samples for every candidate");
    }
  }
}

bool sameMount(const CameraPlacementCandidate& a, const CameraPlacementCandidate& b) {
  const auto difference = glm::dvec3(a.frame.worldFromCamera[3] - b.frame.worldFromCamera[3]);
  return glm::dot(difference, difference) <= kCameraLayoutSameMountMetres * kCameraLayoutSameMountMetres;
}

class CoverageCounter {
public:
  CoverageCounter(std::span<const CameraLayoutTarget> targets,
                  std::span<const CameraLayoutCameraEvidence> evidence,
                  std::span<const CameraPlacementCandidate> candidates)
      : targets_(targets), evidence_(evidence), candidates_(candidates) {
    validateLayout(targets, evidence, candidates);
    for (const auto& target : targets) {
      confirmed_.emplace_back(target.sampleCount);
      uncertain_.emplace_back(target.sampleCount);
    }
  }

  bool available(size_t index) const {
    return index < candidates_.size() && candidates_[index].includedInLayout &&
           std::ranges::none_of(selected_, [&](size_t selected) {
             return selected == index || sameMount(candidates_[index], candidates_[selected]);
           });
  }

  double gain(size_t index) const {
    double gain = 0.0;
    for (size_t target = 0; target < targets_.size(); ++target) {
      const auto& rule = targets_[target].requirement;
      const auto& samples = row(index, target);
      if (samples.empty()) continue;
      size_t newViews = 0;
      for (size_t sample = 0; sample < samples.size(); ++sample)
        newViews += samples[sample] == CameraLayoutSampleState::Covered &&
                    confirmed_[target][sample] < rule.requiredViews;
      gain += rule.weight * double(newViews) / (double(samples.size()) * rule.requiredViews);
    }
    return gain;
  }

  void choose(size_t index) {
    selected_.push_back(index);
    for (size_t target = 0; target < targets_.size(); ++target) {
      const auto& samples = row(index, target);
      for (size_t sample = 0; sample < samples.size(); ++sample) {
        confirmed_[target][sample] += samples[sample] == CameraLayoutSampleState::Covered;
        uncertain_[target][sample] += samples[sample] == CameraLayoutSampleState::Unknown ||
                                      samples[sample] == CameraLayoutSampleState::Disagrees;
      }
    }
  }

  std::vector<CameraLayoutTargetEvidence> targetEvidence() const {
    std::vector<CameraLayoutTargetEvidence> result;
    result.reserve(targets_.size());
    for (size_t target = 0; target < targets_.size(); ++target) {
      const auto& rule = targets_[target].requirement;
      auto& row = result.emplace_back(CameraLayoutTargetEvidence{
          .instanceId = rule.instanceId, .sampleCount = targets_[target].sampleCount,
          .verifiedViews = confirmed_[target]});
      for (size_t sample = 0; sample < row.sampleCount; ++sample) {
        const auto verified = confirmed_[target][sample];
        if (verified >= rule.requiredViews) ++row.metSamples;
        else if (verified + uncertain_[target][sample] >= rule.requiredViews) ++row.unknownSamples;
        else ++row.blindSamples;
      }
    }
    return result;
  }

private:
  const std::vector<CameraLayoutSampleState>& row(size_t candidate, size_t target) const {
    return evidence_[candidate * targets_.size() + target].samples;
  }

  std::span<const CameraLayoutTarget> targets_;
  std::span<const CameraLayoutCameraEvidence> evidence_;
  std::span<const CameraPlacementCandidate> candidates_;
  std::vector<std::vector<uint8_t>> confirmed_;
  std::vector<std::vector<uint8_t>> uncertain_;
  std::vector<size_t> selected_;
};

} // namespace

std::vector<CameraLayoutSurfaceSample> sampleCameraLayoutSurface(
    std::span<const std::array<glm::dvec3, 3>> triangles) {
  if (triangles.size() > kCameraPlacementMaxTargetTriangles) return {};
  struct AreaEntry {
    size_t index;
    double cumulativeArea;
    glm::dvec3 normal;
  };
  std::vector<AreaEntry> entries;
  entries.reserve(triangles.size());
  double area = 0.0;
  for (size_t index = 0; index < triangles.size(); ++index) {
    const auto& triangle = triangles[index];
    if (!std::ranges::all_of(triangle, finite)) return {};
    const auto cross = glm::cross(triangle[1] - triangle[0], triangle[2] - triangle[0]);
    const auto twiceArea = glm::length(cross);
    if (!std::isfinite(twiceArea) || !std::isfinite(area + twiceArea)) return {};
    if (area + twiceArea == area) continue;
    area += twiceArea;
    entries.push_back({index, area, cross / twiceArea});
  }
  if (entries.empty()) return {};

  std::vector<CameraLayoutSurfaceSample> result;
  result.reserve(kCameraLayoutSamplesPerTarget);
  for (size_t index = 0, entry = 0; index < kCameraLayoutSamplesPerTarget; ++index) {
    const auto stratum = area * ((double(index) + 0.5) / double(kCameraLayoutSamplesPerTarget));
    while (entry + 1 < entries.size() && entries[entry].cumulativeArea <= stratum) ++entry;
    const auto lower = entry == 0 ? 0.0 : entries[entry - 1].cumulativeArea;
    const auto upper = entries[entry].cumulativeArea;
    const auto radial = std::sqrt(std::clamp((stratum - lower) / (upper - lower), 0.0, 1.0));
    const auto split = radicalInverseBaseTwo(index + 1);
    const auto& triangle = triangles[entries[entry].index];
    const auto point = triangle[0] + (radial * (1.0 - split)) * (triangle[1] - triangle[0]) +
                       (radial * split) * (triangle[2] - triangle[0]);
    result.push_back({point, entries[entry].normal});
  }
  return result;
}

CameraLayoutCameraEvidence evaluateCameraLayoutSurface(
    const CameraPlacementCandidate& previewCandidate, const SensorCameraSettings& authoredCalibration,
    std::span<const CameraLayoutSurfaceSample> samples, std::span<const float> axialDepth,
    std::span<const uint32_t> instanceIds, uint32_t instanceId, double minimumPixelsPerMetre,
    const CameraPlacementTerrainQuery& query) {
  const auto& preview = previewCandidate.settings;
  validateSensorCameraSettings(preview);
  validateSensorCameraSettings(authoredCalibration);
  validateSensorCameraFrame(previewCandidate.frame);
  if (samples.size() > kCameraLayoutSamplesPerTarget || !instanceId || !std::isfinite(minimumPixelsPerMetre) ||
      minimumPixelsPerMetre < 0.0 || axialDepth.size() != size_t(preview.width) * preview.height ||
      instanceIds.size() != axialDepth.size())
    throw std::invalid_argument("Camera layout surface evidence requires valid samples, density and framebuffer");

  const auto camera = cameraFrame(previewCandidate.frame);
  CameraLayoutCameraEvidence result;
  result.samples.reserve(samples.size());
  for (const auto& sample : samples)
    result.samples.push_back(evaluateSample(sample, camera, preview, authoredCalibration, axialDepth, instanceIds,
                                            instanceId, minimumPixelsPerMetre, query, result));
  return result;
}

CameraLayoutCameraEvidence evaluateCameraLayoutRaycastSurface(
    const CameraPlacementCandidate& candidate, std::span<const CameraLayoutSurfaceSample> samples,
    std::string_view targetEntityId, double minimumPixelsPerMetre, const LidarCast& cast) {
  validateSensorCameraSettings(candidate.settings);
  validateSensorCameraFrame(candidate.frame);
  if (samples.size() > kCameraLayoutSamplesPerTarget || targetEntityId.empty() ||
      !std::isfinite(minimumPixelsPerMetre) || minimumPixelsPerMetre < 0.0 || !cast)
    throw std::invalid_argument("Camera layout raycasts require valid samples, target identity, density and a query");

  const auto camera = cameraFrame(candidate.frame);
  CameraLayoutCameraEvidence result;
  result.samples.reserve(samples.size());
  for (const auto& sample : samples) {
    const auto state = evaluateRaycastSample(sample, camera, candidate.settings, targetEntityId, minimumPixelsPerMetre, cast);
    result.predictedVisible += state == CameraLayoutSampleState::Covered;
    result.samples.push_back(state);
  }
  return result;
}

CameraLayoutSelection selectCameraLayout(
    std::span<const CameraLayoutTarget> targets, std::span<const CameraLayoutCameraEvidence> evidence,
    std::span<const CameraPlacementCandidate> candidates, size_t cameraBudget) {
  if (cameraBudget > kCameraPlacementMaxCandidates)
    throw std::invalid_argument("Camera layout budget exceeds the candidate limit");
  CoverageCounter counter(targets, evidence, candidates);
  CameraLayoutSelection result;
  while (result.steps.size() < cameraBudget) {
    auto best = candidates.size();
    double bestGain = 0.0;
    for (size_t index = 0; index < candidates.size(); ++index) {
      if (!counter.available(index)) continue;
      const auto gain = counter.gain(index);
      if (gain > bestGain) {
        bestGain = gain;
        best = index;
      }
    }
    if (best == candidates.size()) break;
    result.steps.push_back({best, bestGain});
    result.score += bestGain;
    counter.choose(best);
  }
  result.targets = counter.targetEvidence();
  return result;
}

double scoreCameraLayout(
    std::span<const CameraLayoutTarget> targets, std::span<const CameraLayoutCameraEvidence> evidence,
    std::span<const CameraPlacementCandidate> candidates, std::span<const size_t> selectedCandidates) {
  CoverageCounter counter(targets, evidence, candidates);
  double score = 0.0;
  for (const auto index : selectedCandidates) {
    if (!counter.available(index))
      throw std::invalid_argument("Camera layout selection contains an unavailable or co-located mounting candidate");
    score += counter.gain(index);
    counter.choose(index);
  }
  return score;
}

} // namespace container::robotics
