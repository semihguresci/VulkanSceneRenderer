#include "Container/utility/InspectionCharacteristics.h"
#include "Container/utility/ReviewProject.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace container::util {
namespace {

using Outcome = InspectionOutcome;
using Reason = InspectionIndeterminateReason;
using CanonicalUnit = ReviewMeasurementCanonicalUnit;

ContentFingerprint Fingerprint(char digit) {
  return {std::string(64, digit), 120};
}

ReviewMeasurement ModelObservation(double canonical, CanonicalUnit unit = CanonicalUnit::Meters) {
  ReviewMeasurement result{.id = 7, .name = "Bore", .kind = ReviewMeasurementKind::Circle,
      .canonicalUnit = unit, .canonicalValue = canonical,
      .calibrationStatus = ReviewMeasurementCalibrationStatus::Known, .metersPerRendererUnit = 1.0,
      .status = ReviewMeasurementStatus::Verified};
  const auto anchor = ReviewMeasurementAnchor{
      .fromGeometry = true,
      .source = ReviewMeasurementAnchorSource{.object = {
          .sourceKey = "bim", .fingerprint = Fingerprint('a'), .ifcGuid = "1CCCCCCCCCCCCCCCCCCCCC"}},
      .status = ReviewMeasurementStatus::Verified};
  result.anchors = {anchor, anchor, anchor};
  return result;
}

InspectionCharacteristic BoreRule() {
  return {.id = 1, .name = "Bore diameter", .unit = InspectionUnit::Millimeters,
          .nominal = 20.0, .lowerDeviation = -0.05, .upperDeviation = 0.10, .measurementId = 7u};
}

TEST(InspectionCharacteristics, MillimetreBoreValuesUseInclusiveUnroundedLimits) {
  const auto rule = BoreRule();
  ASSERT_TRUE(IsValidInspectionRule(rule));
  constexpr std::array cases{
      std::pair{19.94, Outcome::BelowLowerLimit}, std::pair{19.95, Outcome::Pass},
      std::pair{20.10, Outcome::Pass}, std::pair{20.11, Outcome::AboveUpperLimit},
      std::pair{20.104, Outcome::AboveUpperLimit},
  };
  for (const auto [millimeters, expected] : cases) {
    SCOPED_TRACE(millimeters);
    const auto commandValue = CanonicalInspectionValue(millimeters, InspectionUnit::Millimeters);
    ASSERT_TRUE(commandValue);
    const auto measurement = ModelObservation(*commandValue);
    const auto evaluated = EvaluateInspectionCharacteristic(rule, &measurement);
    EXPECT_EQ(evaluated.outcome, expected);
    EXPECT_EQ(evaluated.reason, Reason::None);
    ASSERT_TRUE(evaluated.measured && evaluated.signedDeviation);
    EXPECT_NEAR(*evaluated.measured, millimeters, 1e-12);
    EXPECT_NEAR(*evaluated.signedDeviation, millimeters - 20.0, 1e-12);
    EXPECT_EQ(evaluated.lowerLimit, 19.95);
    EXPECT_EQ(evaluated.upperLimit, 20.10);
    if (millimeters == 20.104) EXPECT_EQ(std::round(*evaluated.measured * 100.0), 2010.0);
  }
}

TEST(InspectionCharacteristics, MetreInputAndIndependentExclusiveBoundariesPreserveEquality) {
  auto rule = BoreRule();
  rule.unit = InspectionUnit::Meters;
  rule.nominal = 0.020;
  rule.lowerDeviation = -0.00005;
  rule.upperDeviation = 0.00010;
  rule.includeLower = false;
  auto measurement = ModelObservation(0.01995);
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).outcome, Outcome::BelowLowerLimit);
  measurement.canonicalValue = 0.02010;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).outcome, Outcome::Pass);
  rule.includeLower = true;
  rule.includeUpper = false;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).outcome, Outcome::AboveUpperLimit);
  measurement.canonicalValue = 0.01995;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).outcome, Outcome::Pass);
  measurement.canonicalValue = 0.020104;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).outcome, Outcome::AboveUpperLimit);

  // One representable double above the inclusive limit is already outside.
  rule.includeUpper = true;
  measurement.canonicalValue = std::nextafter(0.02010, std::numeric_limits<double>::infinity());
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).outcome, Outcome::AboveUpperLimit);
}

TEST(InspectionCharacteristics, MissingOrStaleMeasurementsKeepRuleLimitsAndAnExplicitReason) {
  const auto rule = BoreRule();
  const auto missing = EvaluateInspectionCharacteristic(rule);
  EXPECT_EQ(missing.outcome, Outcome::Indeterminate);
  EXPECT_EQ(missing.reason, Reason::MissingObservation);
  EXPECT_EQ(missing.lowerLimit, 19.95);
  EXPECT_EQ(missing.upperLimit, 20.10);
  EXPECT_FALSE(missing.measured);
  EXPECT_FALSE(missing.provenance);

  auto measurement = ModelObservation(0.020);
  measurement.anchors.back().status = ReviewMeasurementStatus::SourceChanged;
  const auto staleAnchor = EvaluateInspectionCharacteristic(rule, &measurement);
  EXPECT_EQ(staleAnchor.reason, Reason::SourceChanged);
  EXPECT_EQ(staleAnchor.outcome, Outcome::Indeterminate);
  EXPECT_FALSE(staleAnchor.signedDeviation);
  ASSERT_TRUE(staleAnchor.provenance);
  EXPECT_EQ(staleAnchor.provenance->sources.size(), 1u);
  measurement.anchors.back().status = ReviewMeasurementStatus::Unresolved;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).reason, Reason::UnresolvedObservation);
  measurement.status = ReviewMeasurementStatus::Ambiguous;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).reason, Reason::AmbiguousObservation);
  measurement.id = 10;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &measurement).reason, Reason::MissingObservation);
}

TEST(InspectionCharacteristics, CanonicalDimensionsMustBeComparableAndBackedByVerifiedGeometry) {
  const auto lengthRule = BoreRule();
  auto measurement = ModelObservation(0.020, CanonicalUnit::RendererUnits);
  measurement.calibrationStatus = ReviewMeasurementCalibrationStatus::Unknown;
  EXPECT_EQ(EvaluateInspectionCharacteristic(lengthRule, &measurement).reason, Reason::UnknownUnits);
  measurement.calibrationStatus = ReviewMeasurementCalibrationStatus::Incompatible;
  EXPECT_EQ(EvaluateInspectionCharacteristic(lengthRule, &measurement).reason, Reason::IncompatibleUnits);
  measurement = ModelObservation(0.020);
  measurement.anchors.front().fromGeometry = false;
  EXPECT_EQ(EvaluateInspectionCharacteristic(lengthRule, &measurement).reason, Reason::UnverifiedObservation);
  measurement = ModelObservation(std::numeric_limits<double>::infinity());
  EXPECT_EQ(EvaluateInspectionCharacteristic(lengthRule, &measurement).reason, Reason::InvalidValue);

  auto angular = BoreRule();
  angular.unit = InspectionUnit::Degrees;
  angular.nominal = 90.0;
  angular.lowerDeviation = angular.upperDeviation = 0.0;
  measurement = ModelObservation(std::numbers::pi / 2.0, CanonicalUnit::Radians);
  measurement.kind = ReviewMeasurementKind::PointAngle;
  measurement.calibrationStatus = ReviewMeasurementCalibrationStatus::Unknown;
  measurement.metersPerRendererUnit.reset();
  EXPECT_EQ(EvaluateInspectionCharacteristic(angular, &measurement).outcome, Outcome::Pass);
  EXPECT_EQ(EvaluateInspectionCharacteristic(lengthRule, &measurement).reason, Reason::IncompatibleUnits);

  auto area = BoreRule();
  area.unit = InspectionUnit::SquareCentimeters;
  area.nominal = 4.0;
  measurement = ModelObservation(0.0004, CanonicalUnit::SquareMeters);
  EXPECT_EQ(EvaluateInspectionCharacteristic(area, &measurement).measured, 4.0);
  auto volume = BoreRule();
  volume.unit = InspectionUnit::CubicMillimeters;
  volume.nominal = 4000.0;
  measurement = ModelObservation(0.000004, CanonicalUnit::CubicMeters);
  EXPECT_EQ(EvaluateInspectionCharacteristic(volume, &measurement).measured, 4000.0);
  EXPECT_EQ(EvaluateInspectionCharacteristic(area, &measurement).reason, Reason::IncompatibleUnits);
}

TEST(InspectionCharacteristics, DeduplicatesAnchorRevisionsAndRetainsABaselineAfterVerifiedReattachment) {
  auto rule = BoreRule();
  auto model = ModelObservation(0.0201);
  rule.baseline = InspectionProvenanceForMeasurement(model);
  ASSERT_EQ(rule.baseline->sources.size(), 1u);
  EXPECT_EQ(rule.baseline->reference, "7");
  const auto original = *rule.baseline;
  EXPECT_FALSE(EvaluateInspectionCharacteristic(rule, &model).differentSourceRevision);

  model.id = 8;
  rule.measurementId = model.id;
  model.canonicalValue = 0.020104;
  for (auto &anchor : model.anchors) anchor.source->object.fingerprint = Fingerprint('b');
  const auto reattached = EvaluateInspectionCharacteristic(rule, &model);
  EXPECT_EQ(reattached.outcome, Outcome::AboveUpperLimit);
  EXPECT_TRUE(reattached.differentSourceRevision);
  ASSERT_TRUE(reattached.provenance);
  EXPECT_EQ(reattached.provenance->reference, "8");
  EXPECT_EQ(reattached.provenance->sources.front().fingerprint, Fingerprint('b'));
  EXPECT_EQ(*rule.baseline, original);

  model.anchors.back().source->object.fingerprint = Fingerprint('a');
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule, &model).reason, Reason::AmbiguousObservation);
}

TEST(InspectionCharacteristics, RegisteredSurveyUsesItsOwnUnitAndTwoIndependentRevisionWitnesses) {
  auto rule = BoreRule();
  rule.measurementId.reset();
  rule.survey = InspectionSurveyObservation{.value = 0.02010, .unit = InspectionUnit::Meters, .verified = true,
      .provenance = {.origin = InspectionObservationOrigin::RegisteredSurvey,
          .sources = {{std::string(kInspectionSurveyDatasetSourceKey), Fingerprint('a')},
                      {std::string(kInspectionSurveyObservationSourceKey), Fingerprint('b')}},
          .reference = "Bore 04", .registration = "Survey alignment 01"}};
  auto evaluated = EvaluateInspectionCharacteristic(rule);
  ASSERT_TRUE(evaluated.provenance && evaluated.measured);
  EXPECT_EQ(evaluated.outcome, Outcome::Pass);
  EXPECT_EQ(evaluated.provenance->origin, InspectionObservationOrigin::RegisteredSurvey);
  EXPECT_EQ(evaluated.provenance->sources.size(), 2u);
  EXPECT_NEAR(*evaluated.measured, 20.10, 1e-12);
  rule.baseline = rule.survey->provenance;
  std::ranges::reverse(rule.survey->provenance.sources);
  EXPECT_FALSE(EvaluateInspectionCharacteristic(rule).differentSourceRevision);
  rule.survey->verified = false;
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule).reason, Reason::UnverifiedObservation);
  rule.survey->verified = true;
  rule.survey->provenance.sources.pop_back();
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule).reason, Reason::UnregisteredSurvey);
}

TEST(InspectionCharacteristics, RejectsInvertedNonFiniteOrUnrepresentableRules) {
  auto rule = BoreRule();
  rule.lowerDeviation = 0.05;
  EXPECT_FALSE(IsValidInspectionRule(rule));
  EXPECT_EQ(EvaluateInspectionCharacteristic(rule).reason, Reason::InvalidRule);
  rule = BoreRule();
  rule.upperDeviation = std::numeric_limits<double>::infinity();
  EXPECT_FALSE(IsValidInspectionRule(rule));
  rule = BoreRule();
  rule.upperDeviation = std::numeric_limits<double>::denorm_min();
  EXPECT_FALSE(IsValidInspectionRule(rule));
  rule.lowerDeviation = rule.upperDeviation = 0.0;
  EXPECT_TRUE(IsValidInspectionRule(rule));
  rule.includeLower = false;
  EXPECT_FALSE(IsValidInspectionRule(rule));
}

} // namespace
} // namespace container::util
