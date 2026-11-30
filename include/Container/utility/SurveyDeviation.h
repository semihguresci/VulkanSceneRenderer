#pragma once

#include "Container/utility/SurveyRegistration.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace container::util {

struct SurveyDeviationSettings {
  double toleranceMetres{0.01};
  double coverageRadiusMetres{0.10};
  double searchRadiusMetres{1.0};
  double ambiguityMetres{0.002};
  bool operator==(const SurveyDeviationSettings&) const = default;
};

struct SurveyDeviationOccurrence {
  std::string id, globalId, name;
};

struct SurveyDeviationTriangle {
  std::array<SitePoint, 3> vertices{};
  uint32_t occurrenceIndex{};
};

struct SurveySurfaceMatch {
  uint32_t occurrenceIndex{};
  SitePoint surfaceMetres{};
  double distanceMetres{};
};

struct SurveyDeviationSample {
  SitePoint projectMetres{};
  std::optional<SurveySurfaceMatch> match{};
  // The nearest different occurrence when its distance exceeds the best by
  // at most ambiguityMetres. These samples do not contribute to statistics
  // or coverage. The primary and competing design points stay inspectable.
  std::optional<SurveySurfaceMatch> competingMatch{};
};

struct SurveyDeviationElement {
  SurveyDeviationOccurrence occurrence;
  size_t sampleCount{}, aboveToleranceCount{}, ambiguousCount{};
  // Range of original sample indices in result.elementSampleIndices.
  size_t sampleIndexOffset{};
  // Worst unique evidence, with the lowest original index resolving ties.
  std::optional<uint32_t> representativeSampleIndex{};
  std::optional<double> medianMetres{}, p95Metres{}, maximumMetres{};
  size_t observedProbeCount{}, probeCount{};
  double observedAreaSquareMetres{}, totalAreaSquareMetres{};
};

struct SurveyCoverageProbe {
  SitePoint projectMetres{};
  uint32_t occurrenceIndex{};
  double areaSquareMetres{};
  bool observed{};
};

struct SurveyDeviationResult {
  SurveyDeviationSettings settings;
  // Samples are in exactly the same order as the original XYZ file.
  std::vector<SurveyDeviationSample> samples;
  std::vector<SurveyDeviationElement> elements;
  // One source-order slice per element, including only unique accepted matches.
  std::vector<uint32_t> elementSampleIndices;
  std::vector<SurveyCoverageProbe> coverage;
  // Nominal area per design probe. It can grow to satisfy the bounded probe
  // budget independently of the fixed measured-point evidence radius.
  double coverageTargetAreaSquareMetres{};
  size_t triangleCount{}, degenerateTriangleCount{};
  size_t matchedSampleCount{}, ambiguousSampleCount{}, unmatchedSampleCount{};
  double elapsedMilliseconds{};
  size_t estimatedPeakBytes{};
};

inline constexpr size_t kMaxSurveyDeviationTriangles = 1'000'000;
inline constexpr size_t kMaxSurveyCoverageProbes = 2'000'000;

void ValidateSurveyDeviationSettings(const SurveyDeviationSettings&);
[[nodiscard]] SurveyDeviationResult BuildSurveyDeviation(const SurveyCloud&, const SurveyRegistration&,
    std::vector<SurveyDeviationOccurrence>, std::span<const SurveyDeviationTriangle>, SurveyDeviationSettings,
    std::stop_token = {});

} // namespace container::util
