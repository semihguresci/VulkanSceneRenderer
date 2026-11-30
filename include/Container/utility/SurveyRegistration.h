#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

namespace container::util {

enum class SurveyAxisOrder { XyzYUp, EastingNorthingHeight };
enum class SurveyRegistrationMethod { Unregistered, Manual, LandmarkFit };

struct SurveyProfile {
  SurveyAxisOrder axes{SurveyAxisOrder::EastingNorthingHeight};
  double metresPerUnit{1.0};
  bool operator==(const SurveyProfile&) const = default;
};

struct SurveySample {
  SitePoint xyz{};
  std::optional<std::array<uint8_t, 3>> rgb;
  bool operator==(const SurveySample&) const = default;
};

struct SurveyCloud {
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  std::vector<SurveySample> samples;
};

struct SurveyLandmark {
  uint32_t sampleIndex{};
  SitePoint projectMetres{};
  bool checkOnly{};
  bool operator==(const SurveyLandmark&) const = default;
};

struct SurveyTarget {
  std::filesystem::path ifcPath;
  ContentFingerprint fingerprint;
  SiteMatrix projectFromIfcMetres{};
  double metresPerIfcUnit{1.0};
  bool operator==(const SurveyTarget&) const = default;
};

struct SurveyRegistration {
  std::filesystem::path surveyPath;
  ContentFingerprint surveyFingerprint;
  SurveyTarget target;
  SurveyProfile profile;
  // Raw XYZ of the first recorded sample. A subtraction in double precision
  // precedes unit and axis conversion.
  SitePoint origin{};
  SiteMatrix projectFromRebasedMetres{};
  SurveyRegistrationMethod method{SurveyRegistrationMethod::Unregistered};
  std::vector<SurveyLandmark> landmarks;
  bool visible{true};
  bool operator==(const SurveyRegistration&) const = default;
};

struct SurveyLandmarkResidual {
  SitePoint deltaMetres{};
  double distanceMetres{};
};

struct SurveyFit {
  SiteMatrix projectFromRebasedMetres{};
  // Entries are in the same order as the registration's landmarks.
  std::vector<SurveyLandmarkResidual> residuals;
  std::optional<double> fitRmsMetres, checkRmsMetres;
  double maximumMetres{};
};

inline constexpr size_t kMaxSurveySamples = 2'000'000;
inline constexpr size_t kMaxSurveyDisplaySamples = 100'000;
inline constexpr size_t kMaxSurveyLandmarks = 64;

void ValidateSurveyProfile(const SurveyProfile&);
[[nodiscard]] SitePoint RebasedSurveyMetres(const SurveyProfile&, SitePoint origin, SitePoint xyz);
// Angles are applied about X, then Y, then Z. The translation locates the
// raw survey origin in project metres.
[[nodiscard]] SiteMatrix MakeSurveyPose(SitePoint translationMetres, SitePoint rotationDegrees);
[[nodiscard]] SitePoint SurveyProjectPoint(const SurveyRegistration&, SitePoint xyz);
[[nodiscard]] SurveyFit FitSurveyLandmarks(const SurveyCloud&, const SurveyRegistration&);
[[nodiscard]] SurveyFit EvaluateSurveyLandmarks(const SurveyCloud&, const SurveyRegistration&);
[[nodiscard]] std::vector<uint32_t> SurveyDisplayIndices(size_t sampleCount,
                                                       size_t limit = kMaxSurveyDisplaySamples);

[[nodiscard]] SurveyCloud ReadSurveyXyz(const std::filesystem::path&, std::stop_token = {});
// The portable sidecar carries paths, fingerprints, and the solved alignment.
// The editor checks those witnesses against the active cloud and IFC source.
void ValidateSurveyRegistration(const SurveyRegistration&);
[[nodiscard]] SurveyRegistration LoadSurveyRegistration(const std::filesystem::path&);
void SaveSurveyRegistration(const std::filesystem::path&, const SurveyRegistration&);

} // namespace container::util
