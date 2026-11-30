#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace container::util {

struct ReviewMeasurement;
inline constexpr std::size_t kMaxInspectionChecks = 16384;

enum class InspectionUnit {
  Meters, Centimeters, Millimeters,
  SquareMeters, SquareCentimeters, SquareMillimeters,
  CubicMeters, CubicCentimeters, CubicMillimeters,
  Degrees, Radians,
};

enum class InspectionObservationOrigin { ModelGeometry, RegisteredSurvey };

struct InspectionSourceRevision {
  std::string sourceKey;
  ContentFingerprint fingerprint;
  bool operator==(const InspectionSourceRevision &) const = default;
};

struct InspectionObservationProvenance {
  InspectionObservationOrigin origin{InspectionObservationOrigin::ModelGeometry};
  std::vector<InspectionSourceRevision> sources;
  std::string reference;
  std::string registration;
  bool operator==(const InspectionObservationProvenance &) const = default;
};

inline constexpr std::string_view kInspectionSurveyDatasetSourceKey = "survey dataset";
inline constexpr std::string_view kInspectionSurveyObservationSourceKey = "registered survey observation";

struct InspectionSurveyObservation {
  double value{};
  InspectionUnit unit{InspectionUnit::Millimeters};
  bool verified{};
  InspectionObservationProvenance provenance{.origin = InspectionObservationOrigin::RegisteredSurvey};
  bool operator==(const InspectionSurveyObservation &) const = default;
};

struct InspectionCharacteristic {
  uint32_t id{};
  std::string name;
  InspectionUnit unit{InspectionUnit::Millimeters};
  double nominal{};
  // Deviations are signed and use the same authored unit as the nominal.
  double lowerDeviation{};
  double upperDeviation{};
  bool includeLower{true};
  bool includeUpper{true};
  std::optional<uint32_t> measurementId;
  std::optional<InspectionSurveyObservation> survey;
  // Preserve the first accepted binding separately from the current attachment.
  std::optional<InspectionObservationProvenance> baseline;
  bool operator==(const InspectionCharacteristic &) const = default;
};

enum class InspectionOutcome { Pass, BelowLowerLimit, AboveUpperLimit, Indeterminate };

enum class InspectionIndeterminateReason {
  None, InvalidRule, MissingObservation, UnverifiedObservation, SourceChanged,
  UnresolvedObservation, AmbiguousObservation, UnknownUnits, IncompatibleUnits,
  UnregisteredSurvey, InvalidValue,
};

struct InspectionEvaluation {
  InspectionOutcome outcome{InspectionOutcome::Indeterminate};
  InspectionIndeterminateReason reason{InspectionIndeterminateReason::None};
  // Values shown in the characteristic's authored unit. No display rounding.
  std::optional<double> measured;
  std::optional<double> signedDeviation;
  std::optional<double> lowerLimit;
  std::optional<double> upperLimit;
  std::optional<InspectionObservationProvenance> provenance;
  bool differentSourceRevision{};
};

[[nodiscard]] std::string_view InspectionUnitLabel(InspectionUnit unit);
[[nodiscard]] std::string_view InspectionOutcomeLabel(InspectionOutcome outcome);
[[nodiscard]] std::string_view InspectionIndeterminateReasonLabel(InspectionIndeterminateReason reason);

// Canonical units are metres, square metres, cubic metres, and radians.
[[nodiscard]] std::optional<double> CanonicalInspectionValue(double value, InspectionUnit unit);
[[nodiscard]] std::optional<double> InspectionValueInUnit(double canonicalValue, InspectionUnit unit);
[[nodiscard]] bool IsValidInspectionRule(const InspectionCharacteristic &characteristic);
[[nodiscard]] InspectionObservationProvenance InspectionProvenanceForMeasurement(const ReviewMeasurement &measurement);
[[nodiscard]] InspectionEvaluation EvaluateInspectionCharacteristic(
    const InspectionCharacteristic &characteristic, const ReviewMeasurement *measurement = nullptr);

} // namespace container::util
