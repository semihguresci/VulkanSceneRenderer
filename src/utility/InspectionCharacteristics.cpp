#include "Container/utility/InspectionCharacteristics.h"

#include "Container/utility/ReviewProject.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <set>
#include <tuple>
#include <utility>

namespace container::util {
namespace {

using CanonicalUnit = ReviewMeasurementCanonicalUnit;
using Reason = InspectionIndeterminateReason;

struct UnitDefinition {
  CanonicalUnit canonical;
  double unitsPerCanonical;
  std::string_view label;
};

constexpr std::array kUnits{
    UnitDefinition{CanonicalUnit::Meters, 1.0, "m"},
    UnitDefinition{CanonicalUnit::Meters, 100.0, "cm"},
    UnitDefinition{CanonicalUnit::Meters, 1000.0, "mm"},
    UnitDefinition{CanonicalUnit::SquareMeters, 1.0, "m²"},
    UnitDefinition{CanonicalUnit::SquareMeters, 10000.0, "cm²"},
    UnitDefinition{CanonicalUnit::SquareMeters, 1000000.0, "mm²"},
    UnitDefinition{CanonicalUnit::CubicMeters, 1.0, "m³"},
    UnitDefinition{CanonicalUnit::CubicMeters, 1000000.0, "cm³"},
    UnitDefinition{CanonicalUnit::CubicMeters, 1000000000.0, "mm³"},
    UnitDefinition{CanonicalUnit::Radians, 180.0 / std::numbers::pi, "deg"},
    UnitDefinition{CanonicalUnit::Radians, 1.0, "rad"},
};

const UnitDefinition *Definition(InspectionUnit unit) {
  const auto index = static_cast<size_t>(unit);
  return index < kUnits.size() ? &kUnits[index] : nullptr;
}

struct RuleLimits {
  double lower;
  double upper;
  double canonicalNominal;
  double canonicalLower;
  double canonicalUpper;
};

std::optional<RuleLimits> Limits(const InspectionCharacteristic &rule) {
  if (!std::isfinite(rule.nominal) || !std::isfinite(rule.lowerDeviation) ||
      !std::isfinite(rule.upperDeviation) || rule.lowerDeviation > 0.0 || rule.upperDeviation < 0.0)
    return std::nullopt;
  const double lower = rule.nominal + rule.lowerDeviation;
  const double upper = rule.nominal + rule.upperDeviation;
  const auto canonicalNominal = CanonicalInspectionValue(rule.nominal, rule.unit);
  const auto canonicalLower = CanonicalInspectionValue(lower, rule.unit);
  const auto canonicalUpper = CanonicalInspectionValue(upper, rule.unit);
  if (!canonicalNominal || !canonicalLower || !canonicalUpper ||
      (rule.lowerDeviation != 0.0 && *canonicalLower == *canonicalNominal) ||
      (rule.upperDeviation != 0.0 && *canonicalUpper == *canonicalNominal) ||
      (*canonicalLower == *canonicalUpper && (!rule.includeLower || !rule.includeUpper)))
    return std::nullopt;
  return RuleLimits{lower, upper, *canonicalNominal, *canonicalLower, *canonicalUpper};
}

std::vector<InspectionSourceRevision> UniqueSources(std::vector<InspectionSourceRevision> sources) {
  std::ranges::sort(sources, [](const auto &a, const auto &b) {
    return std::tie(a.sourceKey, a.fingerprint.digest, a.fingerprint.byteSize) <
           std::tie(b.sourceKey, b.fingerprint.digest, b.fingerprint.byteSize);
  });
  const auto duplicates = std::ranges::unique(sources);
  sources.erase(duplicates.begin(), duplicates.end());
  return sources;
}

bool ValidFingerprint(const ContentFingerprint &fingerprint) {
  return fingerprint.digest.size() == 64 && std::ranges::all_of(fingerprint.digest, [](char digit) {
    return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
  });
}

bool BoundGeometry(const ReviewMeasurementAnchor &anchor) {
  if (!anchor.fromGeometry || !anchor.source) return false;
  const auto &object = anchor.source->object;
  if (object.sourceKey.empty()) return false;
  const bool ifc = !object.ifcGuid.empty() || !object.ifcSourceId.empty();
  const bool gltf = object.gltfSourceNode && object.gltfPrimitive && object.gltfScene;
  return ifc ? !object.gltfSourceNode && !object.gltfPrimitive && !object.gltfInstance && !object.gltfScene : gltf;
}

bool CoherentRevisions(std::span<const InspectionSourceRevision> sources) {
  return std::ranges::adjacent_find(sources, {}, &InspectionSourceRevision::sourceKey) == sources.end();
}

Reason ObservationReason(ReviewMeasurementStatus status) {
  switch (status) {
  case ReviewMeasurementStatus::Verified: return Reason::None;
  case ReviewMeasurementStatus::Unverified: return Reason::UnverifiedObservation;
  case ReviewMeasurementStatus::SourceChanged: return Reason::SourceChanged;
  case ReviewMeasurementStatus::Unresolved: return Reason::UnresolvedObservation;
  case ReviewMeasurementStatus::Ambiguous: return Reason::AmbiguousObservation;
  }
  return Reason::UnverifiedObservation;
}

Reason ModelEligibility(const ReviewMeasurement &measurement,
                        const InspectionObservationProvenance &provenance, CanonicalUnit ruleUnit) {
  if (const auto reason = ObservationReason(measurement.status); reason != Reason::None) return reason;
  for (const auto &anchor : measurement.anchors)
    if (const auto reason = ObservationReason(anchor.status); reason != Reason::None) return reason;
  if (measurement.anchors.empty() || !std::ranges::all_of(measurement.anchors, BoundGeometry) ||
      !std::ranges::all_of(provenance.sources, [](const auto &source) { return ValidFingerprint(source.fingerprint); }))
    return Reason::UnverifiedObservation;
  if (!CoherentRevisions(provenance.sources)) return Reason::AmbiguousObservation;
  if (measurement.calibrationStatus == ReviewMeasurementCalibrationStatus::Incompatible)
    return Reason::IncompatibleUnits;
  if (measurement.canonicalUnit == CanonicalUnit::RendererUnits ||
      measurement.canonicalUnit == CanonicalUnit::SquareRendererUnits ||
      measurement.canonicalUnit == CanonicalUnit::CubicRendererUnits ||
      (measurement.canonicalUnit != CanonicalUnit::Radians &&
       (measurement.calibrationStatus == ReviewMeasurementCalibrationStatus::Unknown ||
        !measurement.metersPerRendererUnit || !std::isfinite(*measurement.metersPerRendererUnit) ||
        *measurement.metersPerRendererUnit <= 0.0))) return Reason::UnknownUnits;
  if (measurement.canonicalUnit != ruleUnit) return Reason::IncompatibleUnits;
  return Reason::None;
}

bool IsRegisteredSurvey(const InspectionObservationProvenance &provenance) {
  if (provenance.origin != InspectionObservationOrigin::RegisteredSurvey ||
      provenance.reference.empty() || provenance.registration.empty() ||
      !CoherentRevisions(provenance.sources) ||
      !std::ranges::all_of(provenance.sources, [](const auto &source) {
        return !source.sourceKey.empty() && ValidFingerprint(source.fingerprint);
      })) return false;
  return std::ranges::contains(provenance.sources, kInspectionSurveyDatasetSourceKey,
                               &InspectionSourceRevision::sourceKey) &&
         std::ranges::contains(provenance.sources, kInspectionSurveyObservationSourceKey,
                               &InspectionSourceRevision::sourceKey);
}

} // namespace

std::string_view InspectionUnitLabel(InspectionUnit unit) {
  const auto *definition = Definition(unit);
  return definition ? definition->label : std::string_view{};
}

std::string_view InspectionOutcomeLabel(InspectionOutcome outcome) {
  switch (outcome) {
  case InspectionOutcome::Pass: return "Pass";
  case InspectionOutcome::BelowLowerLimit: return "Below lower limit";
  case InspectionOutcome::AboveUpperLimit: return "Above upper limit";
  case InspectionOutcome::Indeterminate: return "Indeterminate";
  }
  return "Indeterminate";
}

std::string_view InspectionIndeterminateReasonLabel(InspectionIndeterminateReason reason) {
  switch (reason) {
  case Reason::None: return {};
  case Reason::InvalidRule: return "The nominal value or limits are invalid";
  case Reason::MissingObservation: return "The attached measurement is missing";
  case Reason::UnverifiedObservation: return "The observation has no verified source evidence";
  case Reason::SourceChanged: return "The observation refers to a changed source revision";
  case Reason::UnresolvedObservation: return "The measurement anchors could not be resolved";
  case Reason::AmbiguousObservation: return "The measurement is ambiguous";
  case Reason::UnknownUnits: return "The observation unit is unresolved";
  case Reason::IncompatibleUnits: return "The characteristic and observation units are incompatible";
  case Reason::UnregisteredSurvey: return "The survey observation has no verified registration evidence";
  case Reason::InvalidValue: return "The observation value is not representable";
  }
  return {};
}

std::optional<double> CanonicalInspectionValue(double value, InspectionUnit unit) {
  const auto *definition = Definition(unit);
  if (!definition) return std::nullopt;
  const double converted = value / definition->unitsPerCanonical;
  if (!std::isfinite(converted) || (converted == 0.0 && value != 0.0)) return std::nullopt;
  return converted;
}

std::optional<double> InspectionValueInUnit(double canonicalValue, InspectionUnit unit) {
  const auto *definition = Definition(unit);
  if (!definition) return std::nullopt;
  const double converted = canonicalValue * definition->unitsPerCanonical;
  return std::isfinite(converted) ? std::optional{converted} : std::nullopt;
}

bool IsValidInspectionRule(const InspectionCharacteristic &characteristic) {
  return Limits(characteristic).has_value();
}

InspectionObservationProvenance InspectionProvenanceForMeasurement(const ReviewMeasurement &measurement) {
  InspectionObservationProvenance provenance{.reference = std::to_string(measurement.id)};
  // A mesh measurement can have thousands of face anchors on the same
  // source. Deduplicate borrowed views before copying fingerprints.
  std::set<std::tuple<std::string_view, std::string_view, uint64_t>> revisions;
  for (const auto &anchor : measurement.anchors) {
    if (anchor.source) {
      const auto &object = anchor.source->object;
      revisions.emplace(object.sourceKey, object.fingerprint.digest, object.fingerprint.byteSize);
    }
  }
  provenance.sources.reserve(revisions.size());
  for (const auto &[key, digest, size] : revisions)
    provenance.sources.push_back({std::string(key), {std::string(digest), size}});
  return provenance;
}

InspectionEvaluation EvaluateInspectionCharacteristic(const InspectionCharacteristic &characteristic,
                                                       const ReviewMeasurement *measurement) {
  InspectionEvaluation result;
  const auto rule = Limits(characteristic);
  if (!rule || (characteristic.measurementId && characteristic.survey)) {
    result.reason = Reason::InvalidRule;
    return result;
  }
  result.lowerLimit = rule->lower;
  result.upperLimit = rule->upper;
  const auto canonicalUnit = Definition(characteristic.unit)->canonical;
  std::optional<double> canonicalValue;
  if (const auto &survey = characteristic.survey) {
    result.provenance = survey->provenance;
    result.provenance->sources = UniqueSources(std::move(result.provenance->sources));
    const auto *unit = Definition(survey->unit);
    if (!IsRegisteredSurvey(*result.provenance)) result.reason = Reason::UnregisteredSurvey;
    else if (!survey->verified) result.reason = Reason::UnverifiedObservation;
    else if (!unit) result.reason = Reason::UnknownUnits;
    else if (unit->canonical != canonicalUnit) result.reason = Reason::IncompatibleUnits;
    else canonicalValue = CanonicalInspectionValue(survey->value, survey->unit);
  } else if (characteristic.measurementId && measurement && *characteristic.measurementId == measurement->id) {
    result.provenance = InspectionProvenanceForMeasurement(*measurement);
    result.reason = ModelEligibility(*measurement, *result.provenance, canonicalUnit);
    if (result.reason == Reason::None) canonicalValue = measurement->canonicalValue;
  } else {
    result.reason = Reason::MissingObservation;
  }

  if (characteristic.baseline && result.provenance) {
    const auto &baseline = *characteristic.baseline;
    result.differentSourceRevision = baseline.origin != result.provenance->origin ||
        UniqueSources(baseline.sources) != result.provenance->sources;
  }
  if (result.reason != Reason::None) return result;
  if (!canonicalValue || !std::isfinite(*canonicalValue)) {
    result.reason = Reason::InvalidValue;
    return result;
  }
  const auto measured = InspectionValueInUnit(*canonicalValue, characteristic.unit);
  const auto deviation = InspectionValueInUnit(*canonicalValue - rule->canonicalNominal, characteristic.unit);
  if (!measured || !deviation) {
    result.reason = Reason::InvalidValue;
    return result;
  }
  result.measured = measured;
  result.signedDeviation = deviation;
  if (*canonicalValue < rule->canonicalLower ||
      (!characteristic.includeLower && *canonicalValue == rule->canonicalLower)) {
    result.outcome = InspectionOutcome::BelowLowerLimit;
  } else if (*canonicalValue > rule->canonicalUpper ||
             (!characteristic.includeUpper && *canonicalValue == rule->canonicalUpper)) {
    result.outcome = InspectionOutcome::AboveUpperLimit;
  } else {
    result.outcome = InspectionOutcome::Pass;
  }
  return result;
}

} // namespace container::util
