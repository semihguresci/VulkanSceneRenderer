#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/utility/IfcFederationWorkspace.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace {
namespace ifc = container::geometry::ifc;
using namespace container::util;

namespace fs = std::filesystem;

std::string readText(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("Missing takeoff fixture");
  return {std::istreambuf_iterator<char>(input), {}};
}

std::string step(std::string_view rows, std::string_view schema = "IFC4") {
  return "ISO-10303-21; HEADER; FILE_SCHEMA(('" + std::string(schema) +
      "')); ENDSEC; DATA; " + std::string(rows) + " ENDSEC; END-ISO-10303-21;";
}

TEST(IfcQuantity, EquivalentSourcesHaveOneWallEachDespiteOpeningAndMultipleMeshes) {
  for (const bool mm : {false, true}) {
    const auto file = mm ? "wall-mm.ifc" : "wall-m.ifc";
    SCOPED_TRACE(file);
    const auto text = readText(fs::path(IFC_TAKEOFF_FIXTURES) / file);
    auto products = ifc::LoadQuantityProductsFromStep(text);
    ASSERT_EQ(products.size(), 1);
    const auto& wall = products.front();
    EXPECT_EQ(wall.sourceId, "#40");
    EXPECT_EQ(wall.guid, "0Vv7NfPLD0JgQvJ34mlIph");
    EXPECT_EQ(wall.ifcClass, "IFCWALL");
    EXPECT_EQ(wall.name, "West wall");
    EXPECT_EQ(wall.type, "Partition 200");
    EXPECT_EQ(wall.storey, "Level 01");
    ASSERT_EQ(wall.quantities.size(), 4);
    const auto& net = wall.quantities[3];
    EXPECT_EQ(net.set, "Qto_WallBaseQuantities");
    EXPECT_EQ(net.name, "NetVolume");
    EXPECT_EQ(net.kind, BimQuantityKind::Volume);
    EXPECT_EQ(net.datatype, "IFCVOLUMEMEASURE");
    EXPECT_EQ(net.originalValue, mm ? "2000000000.0" : "2.0");
    EXPECT_EQ(net.originalUnit, mm ? "mm3" : "m3");
    EXPECT_FALSE(net.explicitUnit);
    ASSERT_TRUE(net.canonicalValue) << net.diagnostic;
    EXPECT_DOUBLE_EQ(*net.canonicalValue, 2.);
    EXPECT_EQ(wall.quantities[0].canonicalValue, 4.);
    EXPECT_EQ(wall.quantities[1].canonicalValue, 10.);
    EXPECT_EQ(wall.quantities[2].name, "GrossVolume");
    ASSERT_TRUE(wall.quantities[2].canonicalValue);
    EXPECT_DOUBLE_EQ(*wall.quantities[2].canonicalValue, 2.4);

    // Check that the real fixtures contain a cut wall and multiple draws.
    // The quantity reader has no geometry input and never uses either value.
    const auto model = ifc::LoadFromStep(text);
    ASSERT_GE(model.elements.size(), 2);
    glm::dvec3 low(1e20), high(-1e20);
    double volume = 0;
    for (const auto& element : model.elements) {
      EXPECT_EQ(element.sourceId, wall.sourceId);
      const auto range = std::ranges::find(model.meshRanges, element.meshId,
          &container::geometry::dotbim::MeshRange::meshId);
      ASSERT_NE(range, model.meshRanges.end());
      for (uint32_t i = range->firstIndex; i < range->firstIndex + range->indexCount; i += 3) {
        glm::dvec3 triangle[3];
        for (uint32_t j = 0; j < 3; ++j) {
          const auto& vertex = model.vertices.at(model.indices.at(i + j));
          triangle[j] = glm::dvec3(element.transform * glm::vec4(vertex.position, 1));
          low = glm::min(low, triangle[j]);
          high = glm::max(high, triangle[j]);
        }
        volume += glm::dot(triangle[0], glm::cross(triangle[1], triangle[2])) / 6;
      }
    }
    const auto size = high - low;
    EXPECT_NEAR(size.x * size.y * size.z, 2.4, 1e-5);
    EXPECT_NEAR(std::abs(volume), 2., 1e-5);
  }
}

class IfcQuantityWorkspace : public testing::Test {
 protected:
  void SetUp() override {
    directory = fs::temp_directory_path() / ("ifc-takeoff-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    created = fs::create_directory(directory);
    ASSERT_TRUE(created);
  }
  void TearDown() override {
    std::error_code error;
    if (created)
      fs::remove_all(directory, error);
  }
  fs::path directory;
  bool created{};
};

TEST_F(IfcQuantityWorkspace, RebuildsFromFilesAndKeepsLostIdentityAfterReplacingTheMillimetreWall) {
  const auto path = directory / "walls.vsrfederation";
  IfcFederationWorkspace document{.key = "walls"};
  BimTakeoffDefinition query{"Qto_WallBaseQuantities", "NetVolume", BimQuantityKind::Volume,
                             BimTakeoffGrouping::Class};
  for (const auto* file : {"wall-m.ifc", "wall-mm.ifc"}) {
    const auto local = directory / file;
    fs::copy_file(fs::path(IFC_TAKEOFF_FIXTURES) / file, local);
    document.sources.push_back({.key = file, .name = file, .path = local,
                                .fingerprint = FingerprintFileContent(local)});
    query.selected.push_back({file, "#40", "0Vv7NfPLD0JgQvJ34mlIph"});
  }

  // Reopen from the stored paths with no cached drawables or LOD data.
  const auto recompute = [&] {
    std::vector<BimTakeoffSource> sources;
    for (const auto& source : document.sources) {
      EXPECT_EQ(InspectIfcFederationSource(source).status, IfcFederationSourceStatus::Identical);
      sources.push_back({{source.key, source.fingerprint}, ifc::LoadQuantityProductsFromStep(readText(source.path))});
    }
    return document.takeoff ? ComputeBimTakeoff(document.takeoff->definition, sources, &*document.takeoff)
                            : ComputeBimTakeoff(query, sources);
  };
  const auto initial = recompute();
  EXPECT_DOUBLE_EQ(initial.total, 4.);
  document.takeoff = initial.record;
  SaveIfcFederationWorkspace(path, document);
  document = LoadIfcFederationWorkspace(path);
  ASSERT_TRUE(document.takeoff);
  const auto reopened = recompute();
  EXPECT_EQ(reopened.record, initial.record);
  EXPECT_EQ(reopened.coverage.included, 2);
  EXPECT_DOUBLE_EQ(reopened.total, 4.);

  SaveBimTakeoff(directory / "report.json", reopened, false);
  SaveBimTakeoff(directory / "report.csv", reopened, true);
  const auto report = nlohmann::json::parse(readText(directory / "report.json"));
  ASSERT_EQ(report.at("contributions").size(), 2);
  double jsonTotal{};
  for (const auto& row : report.at("contributions")) {
    EXPECT_EQ(row.at("status"), "included");
    EXPECT_EQ(row.at("sourceId"), "#40");
    jsonTotal += row.at("canonicalValue").get<double>();
  }
  EXPECT_DOUBLE_EQ(jsonTotal, reopened.total);
  EXPECT_DOUBLE_EQ(report.at("canonicalTotal").get<double>(), jsonTotal);
  // This fixture has single-line names. Read just the trailing numeric
  // column. The utility tests cover general CSV quoting and embedded lines.
  std::ifstream csv(directory / "report.csv");
  std::string line;
  ASSERT_TRUE(std::getline(csv, line));
  ASSERT_NE(line.find(",canonicalValue"), std::string::npos);
  double csvTotal{};
  size_t included{};
  while (std::getline(csv, line)) {
    if (!line.starts_with("contribution,"))
      continue;
    ASSERT_NE(line.find("\"included\""), std::string::npos);
    csvTotal += std::stod(line.substr(line.rfind(',') + 1));
    ++included;
  }
  EXPECT_EQ(included, 2);
  EXPECT_DOUBLE_EQ(csvTotal, jsonTotal);

  // Keep the STEP id and byte count, but give the replacement wall a new
  // GlobalId. The original selection must never silently select that wall.
  auto& second = document.sources.at(1);
  auto changed = readText(second.path);
  const auto offset = changed.find(query.selected[1].guid);
  ASSERT_NE(offset, std::string::npos);
  changed[offset] = '1';
  std::ofstream(second.path, std::ios::binary) << changed;
  const auto inspected = InspectIfcFederationSource(second);
  ASSERT_EQ(inspected.status, IfcFederationSourceStatus::Changed);
  ASSERT_TRUE(inspected.fingerprint);
  ASSERT_EQ(inspected.fingerprint->byteSize, second.fingerprint.byteSize);
  second.fingerprint = *inspected.fingerprint;
  auto revisions = initial.record.revisions;
  revisions.at(1).fingerprint = second.fingerprint;
  EXPECT_TRUE(BimTakeoffStale(*document.takeoff, revisions));
  const auto revised = recompute();
  EXPECT_FALSE(BimTakeoffStale(revised.record, revisions));
  EXPECT_EQ(revised.coverage.included, 1);
  EXPECT_EQ(revised.coverage.excluded, 1);
  EXPECT_EQ(revised.coverage.unresolved, 1);
  EXPECT_DOUBLE_EQ(revised.total, 2.);
  ASSERT_EQ(revised.record.unresolved.size(), 1);
  EXPECT_EQ(revised.record.unresolved.front(), query.selected[1]);
  document.takeoff = revised.record;
  SaveIfcFederationWorkspace(path, document);
  document = LoadIfcFederationWorkspace(path);
  ASSERT_EQ(document.takeoff, revised.record);
  EXPECT_EQ(recompute().record, revised.record);
}

TEST(IfcQuantity, ExplicitUnitsOverrideProjectAndConversionFactorsUseTheirOwnBaseUnit) {
  const auto products = ifc::LoadQuantityProductsFromStep(step(R"(
#1=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);
#2=IFCSIUNIT(*,.AREAUNIT.,.CENTI.,.SQUARE_METRE.);
#3=IFCSIUNIT(*,.VOLUMEUNIT.,$,.CUBIC_METRE.);
#4=IFCUNITASSIGNMENT((#1,#2,#3));
#5=IFCPROJECT('project',$,$,$,$,$,$,$,#4);
#6=IFCDIMENSIONALEXPONENTS(1,0,0,0,0,0,0);
#7=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(304.8),#1);
#8=IFCCONVERSIONBASEDUNIT(#6,.LENGTHUNIT.,'Foot',#7);
#9=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.08333333333333333),#8);
#10=IFCCONVERSIONBASEDUNIT(#6,.LENGTHUNIT.,'Inch',#9);
#11=IFCDIMENSIONALEXPONENTS(3,0,0,0,0,0,0);
#12=IFCMEASUREWITHUNIT(IFCVOLUMEMEASURE(0.028316846592),#3);
#13=IFCCONVERSIONBASEDUNIT(#11,.VOLUMEUNIT.,'Cubic Foot',#12);
#20=IFCWALL('g',$,$,$,'Wall Type',$,$,$,$);
#21=IFCQUANTITYLENGTH('Breadth',$,#10,12.,$);
#22=IFCQUANTITYAREA('Area',$,$,2.50E+4,$);
#23=IFCQUANTITYVOLUME('Volume',$,#13,1.,$);
#24=IFCQUANTITYCOUNT('Pieces',$,$,42,$);
#25=IFCELEMENTQUANTITY('q',$,'Measured',$,$,(#21,#22,#23,#24));
#26=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#20),#25);
)"));
  ASSERT_EQ(products.size(), 1);
  EXPECT_EQ(products[0].type, "Wall Type");
  const auto& quantities = products.front().quantities;
  ASSERT_EQ(quantities.size(), 4);
  EXPECT_EQ(quantities[0].originalUnit, "Inch");
  EXPECT_TRUE(quantities[0].explicitUnit);
  ASSERT_TRUE(quantities[0].canonicalValue);
  EXPECT_DOUBLE_EQ(*quantities[0].canonicalValue, .3048);
  EXPECT_EQ(quantities[1].originalUnit, "cm2");
  EXPECT_EQ(quantities[1].originalValue, "2.50E+4");
  EXPECT_EQ(quantities[1].canonicalValue, 2.5);
  EXPECT_EQ(quantities[2].canonicalValue, .028316846592);
  EXPECT_EQ(quantities[3].kind, BimQuantityKind::Count);
  EXPECT_EQ(quantities[3].originalUnit, "count");
  EXPECT_EQ(quantities[3].datatype, "IFCCOUNTMEASURE");
  EXPECT_EQ(quantities[3].canonicalValue, 42.);
}

TEST(IfcQuantity, MissingAmbiguousUnsupportedAndInvalidValuesHaveReasons) {
  const auto products = ifc::LoadQuantityProductsFromStep(step(R"(
#1=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);
#2=IFCSIUNIT(*,.LENGTHUNIT.,$,.METRE.);
#3=IFCSIUNIT(*,.AREAUNIT.,.UNKNOWN.,.SQUARE_METRE.);
#4=IFCUNITASSIGNMENT((#1,#2,#3));
#5=IFCPROJECT('project',$,$,$,$,$,$,$,#4);
#6=IFCSIUNIT(*,.VOLUMEUNIT.,$,.CUBIC_METRE.);
#7=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(1.),#8);
#8=IFCCONVERSIONBASEDUNIT($,.LENGTHUNIT.,'cycle',#7);
#9=IFCMEASUREWITHUNIT(IFCAREAMEASURE(1.),#1);
#10=IFCCONVERSIONBASEDUNIT($,.LENGTHUNIT.,'wrong measure',#9);
#11=IFCQUANTITYLENGTH('Length',$,$,1.,$);
#12=IFCQUANTITYVOLUME('Unassigned volume',$,$,1.,$);
#13=IFCQUANTITYAREA('Prefix',$,$,1.,$);
#14=IFCQUANTITYVOLUME('Wrong dimension',$,#1,1.,$);
#15=IFCQUANTITYVOLUME('Missing ref',$,#999,1.,$);
#16=IFCQUANTITYCOUNT('Negative',$,$,-1,$);
#17=IFCQUANTITYCOUNT('Non-finite',$,$,1.E999,$);
#18=IFCQUANTITYLENGTH('Missing value',$,#1,$,$);
#19=IFCQUANTITYLENGTH('Zero from underflow',$,#1,1.E-999,$);
#20=IFCQUANTITYLENGTH('Cyclic unit',$,#8,1.,$);
#21=IFCQUANTITYLENGTH('Bad factor',$,#10,1.,$);
#22=IFCQUANTITYCOUNT('Unit mismatch',$,#2,1,$);
#23=IFCQUANTITYVOLUME('Zero',$,#6,0.,$);
#30=IFCELEMENTQUANTITY('q',$,'Qto',$,$,(#11,#12,#13,#14,#15,#16,#17,#18,#19,#20,#21,#22,#23));
#31=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#40),#30);
#40=IFCWALL('wall',$,$,$,$,$,$,$,$);
)"));
  ASSERT_EQ(products.size(), 1);
  const auto& quantities = products.front().quantities;
  ASSERT_EQ(quantities.size(), 13);
  for (size_t i = 0; i < 12; ++i) {
    SCOPED_TRACE(quantities[i].name);
    EXPECT_FALSE(quantities[i].canonicalValue);
    EXPECT_FALSE(quantities[i].diagnostic.empty());
  }
  EXPECT_NE(quantities[0].diagnostic.find("Ambiguous"), std::string::npos);
  EXPECT_NE(quantities[1].diagnostic.find("Missing"), std::string::npos);
  EXPECT_NE(quantities[2].diagnostic.find("Unsupported"), std::string::npos);
  EXPECT_EQ(quantities[3].originalUnit, "mm");
  EXPECT_EQ(quantities.back().canonicalValue, 0.);
}

TEST(IfcQuantity, InvalidConversionsNeverFallBackToAValidProjectUnit) {
  const auto products = ifc::LoadQuantityProductsFromStep(step(R"(
#1=IFCSIUNIT(*,.LENGTHUNIT.,$,.METRE.);
#2=IFCSIUNIT(*,.AREAUNIT.,$,.SQUARE_METRE.);
#3=IFCUNITASSIGNMENT((#1,#2));
#4=IFCPROJECT('project',$,$,$,$,$,$,$,#3);
#5=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.3048),#1);
#6=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.3048),#2);
#7=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.3048),$);
#8=IFCDIMENSIONALEXPONENTS(2,0,0,0,0,0,0);
#9=IFCDIMENSIONALEXPONENTS(1,0,0,0,0,0,0);
#10=IFCCONVERSIONBASEDUNIT(#8,.LENGTHUNIT.,'Bad exponents',#5);
#11=IFCCONVERSIONBASEDUNIT(#9,.LENGTHUNIT.,'Bad base',#6);
#12=IFCCONVERSIONBASEDUNIT(#9,.LENGTHUNIT.,'Missing base',#7);
#13=IFCCONVERSIONBASEDUNIT(#9,.LENGTHUNIT.,'Missing factor',$);
#14=IFCCONVERSIONBASEDUNIT(#9,.LENGTHUNIT.,'Foot',#5);
#20=IFCQUANTITYLENGTH('A',$,#10,1.,$);
#21=IFCQUANTITYLENGTH('B',$,#11,1.,$);
#22=IFCQUANTITYLENGTH('C',$,#12,1.,$);
#23=IFCQUANTITYLENGTH('D',$,#13,1.,$);
#24=IFCQUANTITYAREA('E',$,#14,1.,$);
#25=IFCQUANTITYLENGTH('F',$,$,1.,$);
#30=IFCELEMENTQUANTITY('q',$,'Qto',$,$,(#20,#21,#22,#23,#24,#25));
#31=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#40),#30);
#40=IFCWALL('wall',$,$,$,$,$,$,$,$);
)"));
  ASSERT_EQ(products.size(), 1);
  const auto& quantities = products.front().quantities;
  ASSERT_EQ(quantities.size(), 6);
  for (size_t i = 0; i < 5; ++i) {
    EXPECT_TRUE(quantities[i].explicitUnit);
    EXPECT_FALSE(quantities[i].canonicalValue);
    EXPECT_NE(quantities[i].diagnostic.find(i == 2 || i == 3 ? "Missing" : "Incompatible"), std::string::npos);
  }
  EXPECT_EQ(quantities[4].originalUnit, "Foot");
  EXPECT_EQ(quantities[5].canonicalValue, 1.);
}

TEST(IfcQuantity, DistinguishesLiteralDotsAndBackslashesFromNestedNames) {
  const auto products = ifc::LoadQuantityProductsFromStep(step(R"(
#1=IFCWALL('wall',$,$,$,$,$,$,$,$);
#2=IFCQUANTITYCOUNT('Parts',$,$,3,$);
#3=IFCQUANTITYCOUNT('Parts',$,$,5,$);
#4=IFCPHYSICALCOMPLEXQUANTITY('B\\C',$,(#3),'layer',$,$);
#5=IFCELEMENTQUANTITY('q1',$,'A.B\\C',$,$,(#2));
#6=IFCELEMENTQUANTITY('q2',$,'A',$,$,(#4));
#7=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#1),IFCPROPERTYSETDEFINITIONSET((#5,#6)));
)"));
  ASSERT_EQ(products.size(), 1);
  const BimTakeoffSource source{{"source", {}}, products};
  const auto total = [&](std::string set) {
    return ComputeBimTakeoff({set, "Parts", BimQuantityKind::Count}, {&source, 1}).total;
  };
  EXPECT_EQ(total(R"(A\.B\\C)"), 3.);
  EXPECT_EQ(total(R"(A.B\\C)"), 5.);
}

TEST(IfcQuantity, SharedAndNestedSetsUseStepIdentityAndOccurrenceOverrides) {
  const auto products = ifc::LoadQuantityProductsFromStep(step(R"(
#10=IFCQUANTITYCOUNT('Panel',$,$,2,$);
#11=IFCPHYSICALCOMPLEXQUANTITY('Section',$,(#10),'section',$,$);
#12=IFCELEMENTQUANTITY('s',$,'Qto_\X2\00C9\X0\tage',$,$,(#11));
#13=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#40,#41),IFCPROPERTYSETDEFINITIONSET((#12,#12)));
#20=IFCQUANTITYCOUNT('Parts',$,$,3,$);
#21=IFCELEMENTQUANTITY('q',$,'Common',$,$,(#20));
#22=IFCWALLTYPE('t',$,'Assigned type',$,$,(#21),$,$,$,.STANDARD.);
#23=IFCRELDEFINESBYTYPE('r',$,$,$,(#40,#41),#22);
#30=IFCQUANTITYCOUNT('Parts',$,$,5,$);
#31=IFCELEMENTQUANTITY('o',$,'Common',$,$,(#30));
#32=IFCRELDEFINESBYPROPERTIES('r2',$,$,$,(#41),#31);
#40=IFCWALL('same',$,'Wall 1',$,$,$,$,$,$);
#41=IFCWALL('same',$,'Wall 2',$,$,$,$,$,$);
#42=IFCSLAB('missing',$,'Slab',$,$,$,$,$,$);
#43=IFCGROUP('group',$,'Group',$,$);
)"));
  ASSERT_EQ(products.size(), 3);
  for (size_t i = 0; i < 2; ++i) {
    EXPECT_EQ(products[i].sourceId, i ? "#41" : "#40");
    EXPECT_EQ(products[i].type, "Assigned type");
    const auto& quantities = products[i].quantities;
    ASSERT_EQ(quantities.size(), 2);
    EXPECT_EQ(quantities[0].set, "Qto_Étage.Section");
    EXPECT_EQ(quantities[0].name, "Panel");
    EXPECT_EQ(quantities[0].canonicalValue, 2.);
    EXPECT_EQ(quantities[1].set, "Common");
    EXPECT_EQ(quantities[1].canonicalValue, i ? 5. : 3.);
  }
  EXPECT_TRUE(products[2].quantities.empty());
}

TEST(IfcQuantity, UnsupportedOrInvalidDirectMeasuresNeverExposeInheritedValues) {
  const auto products = ifc::LoadQuantityProductsFromStep(step(R"(
#1=IFCWALL('wall',$,$,$,$,$,$,$,$);
#2=IFCWALLTYPE('t',$,'Assigned type',$,$,(#3),$,$,$,.STANDARD.);
#3=IFCELEMENTQUANTITY('q1',$,'Qto',$,$,(#4,#5,#6));
#4=IFCQUANTITYCOUNT('Unsupported',$,$,7,$);
#5=IFCQUANTITYCOUNT('Invalid',$,$,8,$);
#6=IFCQUANTITYCOUNT('Inherited',$,$,9,$);
#7=IFCRELDEFINESBYTYPE('r1',$,$,$,(#1),#2);
#8=IFCELEMENTQUANTITY('q2',$,'Qto',$,$,(#9,#10));
#9=IFCQUANTITYWEIGHT('Unsupported',$,$,10.,$);
#10=IFCQUANTITYCOUNT('Invalid',$,$,-1,$);
#11=IFCRELDEFINESBYPROPERTIES('r2',$,$,$,(#1),#8);
)"));
  ASSERT_EQ(products.size(), 1);
  const auto& quantities = products.front().quantities;
  ASSERT_EQ(quantities.size(), 2);
  EXPECT_EQ(quantities[0].name, "Invalid");
  EXPECT_FALSE(quantities[0].canonicalValue);
  EXPECT_EQ(quantities[1].name, "Inherited");
  EXPECT_EQ(quantities[1].canonicalValue, 9.);
}

TEST(IfcQuantity, RejectsAmbiguityCyclesDuplicateStepIdsAndCancelledReads) {
  const auto input = step(R"(
#1=IFCWALL('id',$,$,$,$,$,$,$,$);
#2=IFCELEMENTQUANTITY('q',$,'Qto',$,$,(#4,#5));
#3=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#1),#2);
#4=IFCQUANTITYCOUNT('Parts',$,$,3,$);
#5=IFCQUANTITYCOUNT('Parts',$,$,4,$);
)");
  const BimTakeoffSource source{{"source", {}}, ifc::LoadQuantityProductsFromStep(input)};
  const auto result = ComputeBimTakeoff({"Qto", "Parts", BimQuantityKind::Count}, {&source, 1});
  EXPECT_EQ(result.coverage.invalid, 1);
  EXPECT_EQ(result.total, 0.);
  const auto cyclic = step(R"(
#1=IFCWALL('id',$,$,$,$,$,$,$,$);
#2=IFCELEMENTQUANTITY('q',$,'Qto',$,$,(#4));
#3=IFCRELDEFINESBYPROPERTIES('r',$,$,$,(#1),#2);
#4=IFCPHYSICALCOMPLEXQUANTITY('cycle',$,(#4),'layer',$,$);
)");
  EXPECT_THROW((void)ifc::LoadQuantityProductsFromStep(cyclic), std::runtime_error);
  EXPECT_THROW((void)ifc::LoadFromStep(cyclic), std::runtime_error);
  EXPECT_THROW((void)ifc::LoadQuantityProductsFromStep(step("#1=IFCWALL();#1=IFCWALL();")), std::runtime_error);
  std::stop_source cancel;
  cancel.request_stop();
  EXPECT_THROW((void)ifc::LoadQuantityProductsFromStep(input, cancel.get_token()), ModelImportCancelled);
}

} // namespace
