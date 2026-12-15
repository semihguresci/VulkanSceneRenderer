#include "Container/utility/BimIdsValidation.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <string_view>

namespace container::util::ids {
namespace {

constexpr std::string_view kWall = R"(<entity><name><simpleValue>IFCWALL</simpleValue></name></entity>)";
constexpr std::string_view kFire = R"(<propertySet><simpleValue>Pset_WallCommon</simpleValue></propertySet><baseName><simpleValue>FireRating</simpleValue></baseName>)";

[[nodiscard]] std::string property(std::string_view attributes = {},
                                   std::string_view value = {}) {
  return "<property " + std::string(attributes) + ">" + std::string(kFire) +
         std::string(value) + "</property>";
}

[[nodiscard]] std::string ids(std::string_view required = {},
                              std::string_view applicability = kWall,
                              std::string_view occurs = "maxOccurs=\"unbounded\"") {
  std::string document =
      R"(<ids xmlns="http://standards.buildingsmart.org/IDS" xmlns:xs="http://www.w3.org/2001/XMLSchema">
      <info><title>Test set</title></info><specifications>
      <specification name="Wall check" identifier="REQ-01" ifcVersion="IFC4 IFC2X3"><applicability )";
  document += std::string(occurs) + ">" + std::string(applicability) + "</applicability>";
  if (!required.empty()) document += "<requirements>" + std::string(required) + "</requirements>";
  return document + "</specification></specifications></ids>";
}

[[nodiscard]] ModelSource model(std::vector<ModelProperty> properties = {}) {
  return {
      .ifcVersion = "IFC4",
      .elements = {{.guid = "wall-guid", .sourceId = "#42", .name = "West wall",
                    .entity = "IFCWALL", .predefinedType = "STANDARD",
                    .properties = std::move(properties)}},
  };
}

[[nodiscard]] ModelProperty fire(std::string value,
                                  std::string type = "IFCLABEL") {
  return {.propertySet = "Pset_WallCommon", .name = "FireRating",
          .value = std::move(value), .dataType = std::move(type)};
}

constexpr std::string_view kRequiredValue = "<value><simpleValue>EI 60</simpleValue></value>";

TEST(BimIdsValidationTests, ReportsPresentMissingAndWrongValuesWithStableEvidence) {
  const auto document = ids(property("dataType=\"IFCLABEL\"", kRequiredValue));
  const auto good = Validate(document, model({fire("EI 60")}));
  ASSERT_EQ(good.outcome, Outcome::Pass);
  ASSERT_EQ(good.specifications.size(), 1u);
  const auto& specification = good.specifications[0];
  EXPECT_EQ(specification.index, 0u);
  EXPECT_EQ(specification.id, "REQ-01");
  EXPECT_EQ(specification.name, "Wall check");
  EXPECT_EQ(specification.applicableCount, 1u);
  ASSERT_EQ(specification.findings.size(), 1u);
  const auto& finding = specification.findings[0];
  EXPECT_EQ(finding.facet, "property");
  EXPECT_EQ(finding.requirementIndex, 0u);
  EXPECT_EQ(finding.guid, "wall-guid");
  EXPECT_EQ(finding.sourceId, "#42");
  EXPECT_EQ(finding.elementName, "West wall");
  EXPECT_EQ(finding.observed, "EI 60");
  EXPECT_NE(finding.expected.find("EI 60"), std::string::npos);

  const auto missing = Validate(document, model());
  ASSERT_EQ(missing.outcome, Outcome::Fail);
  EXPECT_EQ(missing.specifications[0].findings[0].reason, "property-missing");
  EXPECT_TRUE(missing.specifications[0].findings[0].observed.empty());

  const auto wrong = Validate(document, model({fire("ei 60")}));
  ASSERT_EQ(wrong.outcome, Outcome::Fail);
  EXPECT_EQ(wrong.specifications[0].findings[0].reason, "property-value-mismatch");
  EXPECT_EQ(wrong.specifications[0].findings[0].observed, "ei 60");

  const auto wrongType = Validate(document, model({fire("EI 60", "IFCTEXT")}));
  ASSERT_EQ(wrongType.outcome, Outcome::Fail);
  EXPECT_EQ(wrongType.specifications[0].findings[0].reason, "property-type-mismatch");

  auto empty = fire({});
  empty.presence = PropertyPresence::Empty;
  const auto null = Validate(document, model({empty}));
  ASSERT_EQ(null.outcome, Outcome::Fail);
  EXPECT_EQ(null.specifications[0].findings[0].reason, "property-empty");
}

TEST(BimIdsValidationTests, EnforcesRequiredOptionalAndProhibitedApplicability) {
  const auto requirement = property();
  auto source = model({fire("EI 60")});
  source.elements[0].entity = "IFCDOOR";

  const auto required = Validate(ids(requirement), source);
  ASSERT_EQ(required.outcome, Outcome::Fail);
  EXPECT_EQ(required.specifications[0].applicableCount, 0u);
  EXPECT_EQ(required.specifications[0].findings[0].reason, "no-applicable-elements");

  const auto optional = Validate(ids(requirement, kWall,
      "minOccurs=\"0\" maxOccurs=\"unbounded\""), source);
  ASSERT_EQ(optional.outcome, Outcome::Pass);
  EXPECT_EQ(optional.specifications[0].findings[0].reason, "no-applicable-elements");

  const auto prohibitedIds = ids({}, kWall, "minOccurs=\"0\" maxOccurs=\"0\"");
  const auto prohibited = Validate(prohibitedIds, model());
  ASSERT_EQ(prohibited.outcome, Outcome::Fail);
  EXPECT_EQ(prohibited.specifications[0].findings[0].reason, "prohibited-element");
  EXPECT_EQ(Validate(prohibitedIds, source).outcome, Outcome::Pass);
  EXPECT_EQ(Validate(ids(requirement, kWall, "minOccurs=\"0\" maxOccurs=\"0\""),
                     source).outcome, Outcome::InvalidIds);
}

TEST(BimIdsValidationTests, OptionalPropertyMismatchIsInformationalAndProhibitionChecksValue) {
  const auto optional = ids(property("cardinality=\"optional\"", kRequiredValue));
  const auto missing = Validate(optional, model());
  const auto differing = Validate(optional, model({fire("EI 30")}));
  ASSERT_EQ(missing.outcome, Outcome::Pass);
  ASSERT_EQ(differing.outcome, Outcome::Pass);
  EXPECT_EQ(missing.specifications[0].findings[0].reason, "optional-property-not-satisfied");
  EXPECT_EQ(differing.specifications[0].findings[0].observed, "EI 30");

  const auto prohibited = ids(property("cardinality=\"prohibited\"", kRequiredValue));
  EXPECT_EQ(Validate(prohibited, model()).outcome, Outcome::Pass);
  EXPECT_EQ(Validate(prohibited, model({fire("EI 30")})).outcome, Outcome::Pass);
  const auto fail = Validate(prohibited, model({fire("EI 30"), fire("EI 60")}));
  ASSERT_EQ(fail.outcome, Outcome::Fail);
  EXPECT_EQ(fail.specifications[0].findings[0].reason, "prohibited-property");
}

TEST(BimIdsValidationTests, EnumerationsAndUserDefinedPredefinedTypesRespectCase) {
  constexpr std::string_view applicability = R"(<entity><name><xs:restriction base="xs:string">
      <xs:enumeration value="IFCWALL"/><xs:enumeration value="IFCSLAB"/></xs:restriction></name>
      <predefinedType><simpleValue>USERDEFINED</simpleValue></predefinedType></entity>)";
  constexpr std::string_view enumeration = R"(<value><xs:restriction base="xs:string">
      <xs:enumeration value="EI 30"/><xs:enumeration value="EI 60"/></xs:restriction></value>)";
  auto source = model({fire("EI 30")});
  source.elements[0].predefinedUserDefined = true;
  source.elements[0].predefinedType = "Custom wall";
  EXPECT_EQ(Validate(ids(property({}, enumeration), applicability), source).outcome, Outcome::Pass);

  source.elements[0].properties.push_back(fire("ei 60"));
  const auto mismatch = Validate(ids(property({}, enumeration), applicability), source);
  ASSERT_EQ(mismatch.outcome, Outcome::Fail);
  EXPECT_EQ(mismatch.specifications[0].findings[0].observed, "ei 60");

  const auto wrongCustomCase = ids({}, R"(<entity><name><simpleValue>IFCWALL</simpleValue></name>
      <predefinedType><simpleValue>CUSTOM WALL</simpleValue></predefinedType></entity>)");
  EXPECT_EQ(Validate(wrongCustomCase, source).outcome, Outcome::Fail);
  source.elements[0].predefinedTypeComplete = false;
  EXPECT_EQ(Validate(wrongCustomCase, source).outcome, Outcome::Unsupported);
}

TEST(BimIdsValidationTests, RejectsDisjointEntityNamesBeforeEvaluatingTheModel) {
  constexpr std::string_view slab = "<entity><name><simpleValue>IFCSLAB</simpleValue></name></entity>";
  constexpr std::string_view beam = "<entity><name><simpleValue>IFCBEAM</simpleValue></name></entity>";
  constexpr std::string_view wallOrSlab = R"(<entity><name><xs:restriction base="xs:string">
      <xs:enumeration value="IFCWALL"/><xs:enumeration value="IFCSLAB"/></xs:restriction></name></entity>)";
  const auto noMatch = Validate(ids(slab, kWall, "minOccurs=\"0\" maxOccurs=\"unbounded\""),
                                ModelSource{.ifcVersion = "IFC4"});
  ASSERT_EQ(noMatch.outcome, Outcome::InvalidIds);
  ASSERT_EQ(noMatch.diagnostics.size(), 1u);
  EXPECT_EQ(noMatch.diagnostics[0].reason, "disjoint-entity-classes");
  EXPECT_GT(noMatch.diagnostics[0].line, 0);
  EXPECT_EQ(Validate(ids(wallOrSlab, beam), model()).outcome, Outcome::InvalidIds);

  const auto partiallyOverlapping = ids(kWall, wallOrSlab);
  EXPECT_EQ(Validate(partiallyOverlapping, model()).outcome, Outcome::Pass);
  auto slabModel = model();
  slabModel.elements[0].entity = "IFCSLAB";
  EXPECT_EQ(Validate(partiallyOverlapping, slabModel).outcome, Outcome::Fail);

  constexpr std::string_view pattern = R"(<entity><name><xs:restriction base="xs:string">
      <xs:pattern value="IFCBE.*"/></xs:restriction></name></entity>)";
  EXPECT_EQ(Validate(ids(pattern, kWall), model()).outcome, Outcome::Unsupported);
  EXPECT_EQ(Validate(ids(kWall, pattern), model()).outcome, Outcome::Unsupported);
}

TEST(BimIdsValidationTests, PropertyFacetsConstrainApplicabilityBeforeRequirements) {
  const auto match = property({}, kRequiredValue);
  const auto applicability = std::string(kWall) + match;
  const auto doc = ids(property("cardinality=\"prohibited\""), applicability);
  auto source = model({fire("EI 30")});
  auto second = source.elements[0];
  second.sourceId = "#43";
  second.properties[0].value = "EI 60";
  source.elements.push_back(second);
  const auto result = Validate(doc, source);
  ASSERT_EQ(result.outcome, Outcome::Fail);
  ASSERT_EQ(result.specifications[0].applicableCount, 1u);
  ASSERT_EQ(result.specifications[0].findings.size(), 1u);
  EXPECT_EQ(result.specifications[0].findings[0].sourceId, "#43");
}

std::string range(std::string_view type, std::string_view facets) {
  return "<value><xs:restriction base=\"xs:" + std::string(type) + "\">" +
         std::string(facets) + "</xs:restriction></value>";
}

TEST(BimIdsValidationTests, KeepsIntegerOrderingWithoutConvertingThroughDouble) {
  const auto interval = range("integer", R"(<xs:minExclusive value="-9007199254740993"/>
      <xs:maxInclusive value="9007199254740992"/>)");
  const auto document = ids(property("dataType=\"IFCINTEGER\"", interval));
  for (const auto* inside : {"-9007199254740992", "-0", "+0009007199254740992"})
    EXPECT_EQ(Validate(document, model({fire(inside, "IFCINTEGER")})).outcome, Outcome::Pass);
  for (const auto* outside : {"-9007199254740993", "9007199254740993", "1234567890123456789012345"})
    EXPECT_EQ(Validate(document, model({fire(outside, "IFCINTEGER")})).outcome, Outcome::Fail);
  EXPECT_EQ(Validate(document, model({fire("1.0", "IFCINTEGER")})).outcome, Outcome::Unsupported);
}

TEST(BimIdsValidationTests, ComparesExactDecimalEdgesAndScientificNotation) {
  auto test = [](const char* rule, std::string value) {
    const auto doc = ids(property("dataType=\"IFCREAL\"", range("double", rule)));
    return Validate(doc, model({fire(std::move(value), "IFCREAL")})).outcome;
  };
  constexpr auto low = R"(<xs:minInclusive value="-1e6"/>)";
  EXPECT_EQ(test(low, "-1000001.000001"), Outcome::Pass);
  EXPECT_EQ(test(low, "-1000001.00000100001"), Outcome::Fail);
  constexpr auto high = R"(<xs:maxExclusive value="+1.0E-7"/>)";
  EXPECT_EQ(test(high, "-9.000001e-7"), Outcome::Pass);
  EXPECT_EQ(test(high, "-9.0e-7"), Outcome::Fail);
  constexpr auto zero = R"(<xs:minExclusive value="0.0"/>)";
  EXPECT_EQ(test(zero, "0.000001"), Outcome::Pass);
  EXPECT_EQ(test(zero, "0.00000099999999999999"), Outcome::Fail);
  EXPECT_EQ(test(zero, "nan"), Outcome::Unsupported);
}

TEST(BimIdsValidationTests, ValidatesBothEndsAndConjoinsEnumerations) {
  const auto source = model({fire("2", "IFCINTEGER")});
  const auto evaluate = [&](std::string_view facets) {
    return Validate(ids(property("dataType=\"IFCINTEGER\"", range("integer", facets))), source);
  };
  for (const auto* bad : {
      R"(<xs:minInclusive value="2"/><xs:minExclusive value="1"/>)",
      R"(<xs:maxInclusive value="3"/><xs:maxInclusive value="4"/>)",
      R"(<xs:minInclusive value="2"/><xs:maxExclusive value="2"/>)",
      R"(<xs:minExclusive value="2"/><xs:maxInclusive value="2"/>)",
      R"(<xs:maxInclusive value="2.1"/>)", R"(<xs:minExclusive value=""/>)"}) {
    const auto result = evaluate(bad);
    ASSERT_EQ(result.outcome, Outcome::InvalidIds) << bad;
    ASSERT_FALSE(result.diagnostics.empty());
    EXPECT_TRUE(result.diagnostics.front().message.contains("REQ-01/requirement-1"));
  }
  EXPECT_EQ(evaluate(R"(<xs:minExclusive value="2"/><xs:maxExclusive value="2"/>)").outcome, Outcome::Fail);
  EXPECT_EQ(evaluate(R"(<xs:minInclusive value="2"/><xs:maxInclusive value="2"/>)").outcome, Outcome::Pass);
  EXPECT_EQ(evaluate(R"(<xs:enumeration value="3"/><xs:maxInclusive value="3"/>)").outcome, Outcome::Fail);
  EXPECT_EQ(evaluate(R"(<xs:enumeration value="2"/><xs:maxInclusive value="1"/>)").outcome, Outcome::Fail);
  EXPECT_EQ(evaluate(R"(<xs:enumeration value="2"/><xs:minInclusive value="1"/>)").outcome, Outcome::Pass);
  EXPECT_EQ(Validate(ids(property({}, range("string", R"(<xs:minInclusive value="2"/>)"))),
                     source).outcome, Outcome::InvalidIds);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCLENGTHMEASURE\"",
      range("integer", R"(<xs:minInclusive value="2"/>)"))), source).outcome, Outcome::InvalidIds);
}

TEST(BimIdsValidationTests, MissingMeasureCannotPassByComparingUnscaledValue) {
  const auto requirements = property("dataType=\"IFCLENGTHMEASURE\"",
      range("double", R"(<xs:minInclusive value="2"/>)"));
  auto source = model({fire("1500.0", "IFCLENGTHMEASURE")});
  const auto unresolved = Validate(ids(requirements), source);
  ASSERT_EQ(unresolved.outcome, Outcome::Unsupported);
  const auto& row = unresolved.specifications.at(0).findings.at(0);
  ASSERT_TRUE(row.numeric);
  EXPECT_FALSE(row.numeric->measure.canonicalValue);
  EXPECT_FALSE(row.numeric->measure.diagnostic.empty());
  source.elements.front().properties.front().measure =
      MeasureEvidence{"mm", "project", "m", .001, 1.5, {}};
  const auto failure = Validate(ids(requirements), source);
  ASSERT_EQ(failure.outcome, Outcome::Fail);
  const auto& evidence = failure.specifications.at(0).findings.at(0).numeric;
  ASSERT_TRUE(evidence);
  EXPECT_EQ(evidence->rawValue, "1500.0");
  EXPECT_EQ(evidence->measure.canonicalValue, 1.5);
  ASSERT_TRUE(evidence->lower);
  EXPECT_TRUE(evidence->lower->inclusive);
}

TEST(BimIdsValidationTests, ConvertsBeforeRoundingAtAnExactToleranceBoundary) {
  const auto evaluate = [](const char* value, double factor, const char* rule) {
    auto area = fire(value, "IFCAREAMEASURE");
    area.measure = MeasureEvidence{"mm2", "explicit", "m2", factor, 2., {}};
    return Validate(ids(property({}, range("double", rule))), model({area}));
  };
  constexpr auto inclusive = R"(<xs:minInclusive value="2"/>)";
  constexpr auto exclusive = R"(<xs:minExclusive value="2"/>)";
  auto area = evaluate("1999997", 1e-6, inclusive);
  ASSERT_EQ(area.outcome, Outcome::Pass);
  EXPECT_EQ(area.specifications.at(0).findings.at(0).numeric->measure.canonicalValue, 1.999997);
  EXPECT_EQ(evaluate("2000002.99999999999", 1e-6, exclusive).outcome, Outcome::Fail);
  EXPECT_EQ(evaluate("2.000003E+6", 1e-6, exclusive).outcome, Outcome::Pass);
  EXPECT_EQ(evaluate("19.99997", .1, inclusive).outcome, Outcome::Pass);
  EXPECT_EQ(evaluate("0.9999985", 2., inclusive).outcome, Outcome::Pass);
}

TEST(BimIdsValidationTests, TypedScalarComparisonsUseCanonicalLexicalSemantics) {
  constexpr std::string_view value42 = "<value><simpleValue>42</simpleValue></value>";
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCREAL\"", value42)),
      model({fire("42.0000001", "IFCREAL")})).outcome, Outcome::Pass);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCREAL\"", value42)),
      model({fire("42.001", "IFCREAL")})).outcome, Outcome::Fail);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCINTEGER\"", value42)),
      model({fire("+00042", "IFCINTEGER")})).outcome, Outcome::Pass);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCINTEGER\"",
      "<value><simpleValue>42.0</simpleValue></value>")), model()).outcome, Outcome::InvalidIds);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCBOOLEAN\"",
      "<value><simpleValue>false</simpleValue></value>")),
      model({fire(".F.", "IFCBOOLEAN")})).outcome, Outcome::Pass);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCBOOLEAN\"",
      "<value><simpleValue>FALSE</simpleValue></value>")), model()).outcome, Outcome::InvalidIds);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCREAL\"",
      "<value><simpleValue>+-42</simpleValue></value>")), model()).outcome, Outcome::InvalidIds);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCREAL\"",
      "<value><simpleValue>+INF</simpleValue></value>")), model()).outcome, Outcome::Unsupported);
  EXPECT_EQ(Validate(ids(property("dataType=\"IFCLOGICAL\"",
      "<value><xs:restriction base=\"xs:string\"><xs:enumeration value=\"true\"/></xs:restriction></value>")),
      model({fire("true", "IFCLOGICAL")})).outcome, Outcome::Pass);
}

TEST(BimIdsValidationTests, AcceptsNamespacedIdsAndSchemaAliasesButRejectsPoisonedNamespaces) {
  constexpr std::string_view prefixed = R"(<i:ids xmlns:i="http://standards.buildingsmart.org/IDS"
      xmlns:q="http://www.w3.org/2001/XMLSchema" xmlns:h="http://www.w3.org/2001/XMLSchema-instance"
      h:schemaLocation="http://standards.buildingsmart.org/IDS https://example.invalid/ids.xsd">
    <i:info><i:title>Test</i:title></i:info>
    <i:specifications><i:specification name="Check" ifcVersion="IFC4">
      <i:applicability maxOccurs="unbounded">
        <i:entity><i:name><q:restriction base="q:string"><q:enumeration value="IFCWALL"/></q:restriction></i:name></i:entity>
      </i:applicability>
    </i:specification></i:specifications></i:ids>)";
  const auto supported = Validate(prefixed, model());
  ASSERT_EQ(supported.outcome, Outcome::Pass);
  EXPECT_EQ(supported.specifications[0].id, "specification-1");

  auto corrupted = std::string(prefixed);
  corrupted.replace(corrupted.find("<i:entity>"), 10, "<i:entity xmlns:i=\"urn:foreign\">");
  EXPECT_EQ(Validate(corrupted, model()).outcome, Outcome::InvalidIds);
}

TEST(BimIdsValidationTests, RejectsMalformedOrOutOfScopeDocumentsExplicitly) {
  const std::array malformed{
      ids(property() + "<bogus/>"),
      ids(property({}, "<value><simpleValue>&name;</simpleValue></value>")),
      ids(property({}, "<value><simpleValue>&#0;</simpleValue></value>")),
      "<!DOCTYPE ids []>" + ids(),
      ids() + ids(),
      ids(property(), kWall, "minOccurs=\"2\" maxOccurs=\"unbounded\""),
  };
  for (const auto& document : malformed) {
    const auto result = Validate(document, model());
    ASSERT_EQ(result.outcome, Outcome::InvalidIds) << document;
    EXPECT_FALSE(result.diagnostics.empty());
  }

  const auto unsupported = Validate(ids("<classification><system><simpleValue>Test</simpleValue>"
      "</system></classification>"), model());
  ASSERT_EQ(unsupported.outcome, Outcome::Unsupported);
  EXPECT_EQ(unsupported.specifications[0].findings[0].reason, "unsupported-requirement");
  EXPECT_EQ(unsupported.specifications[0].findings[0].requirementIndex, 0u);

  const auto pattern = Validate(ids({}, R"(<entity><name><xs:restriction base="xs:string">
      <xs:pattern value="IFCW.*"/></xs:restriction></name></entity>)"), model());
  ASSERT_EQ(pattern.outcome, Outcome::Unsupported);
  EXPECT_EQ(pattern.specifications[0].findings[0].reason, "unsupported-applicability");
  EXPECT_FALSE(pattern.specifications[0].findings[0].requirementIndex);
}

TEST(BimIdsValidationTests, LimitedEvidenceCannotPassAnOptionalOrProhibitedSelection) {
  constexpr std::string_view material = R"(<entity><name><simpleValue>IFCMATERIAL</simpleValue></name></entity>)";
  auto source = model({fire("EI 60")});
  source.supportedEntities = {"IFCWALL"};
  EXPECT_EQ(Validate(ids({}, material, "minOccurs=\"0\" maxOccurs=\"0\""), source).outcome,
            Outcome::Unsupported);
  EXPECT_EQ(Validate(ids({}, ""), source).outcome, Outcome::Unsupported);

  source.elements[0].propertiesComplete = false;
  const auto unknown = Validate(ids(property()), source);
  ASSERT_EQ(unknown.outcome, Outcome::Unsupported);
  EXPECT_EQ(unknown.specifications[0].findings[0].reason, "property-evidence-unavailable");
  EXPECT_EQ(Validate(ids({}, std::string(kWall) + property()), source).outcome, Outcome::Unsupported);

  source.ifcVersion = "IFC4X3_ADD2";
  EXPECT_EQ(Validate(ids(), source).outcome, Outcome::Unsupported);
}

TEST(BimIdsValidationTests, XMLSizeLimitAndCancellationAreExplicit) {
  const std::string tooLarge(kMaxIdsXmlBytes + 1, ' ');
  EXPECT_EQ(Validate(tooLarge, model()).outcome, Outcome::Unsupported);
  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)Validate(ids(), model(), stop.get_token()), ModelImportCancelled);
}

} // namespace
} // namespace container::util::ids
