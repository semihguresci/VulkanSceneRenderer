#include "Container/utility/BimTakeoff.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace container::util {
namespace {

using Kind = BimQuantityKind;
using Group = BimTakeoffGrouping;
using Json = nlohmann::json;
const BimTakeoffDefinition kNet{"Qto_WallBaseQuantities", "NetVolume", Kind::Volume, Group::Class};

BimTakeoffSource Wall(std::string key, bool millimetres = false) {
  IfcQuantityProduct product{"#40", "0Vv7NfPLD0JgQvJ34mlIph", "IFCWALL", "Partition 200", "Level 01", "West wall"};
  product.quantities = {
      {kNet.set, kNet.name, Kind::Volume, "IFCVOLUMEMEASURE", millimetres ? "2000000000." : "2.0",
       millimetres ? "mm3" : "m3", false, 2.0},
      {kNet.set, "GrossVolume", Kind::Volume, "IFCVOLUMEMEASURE", "2.4", "m3", millimetres, 2.4}};
  return {{std::move(key), {std::string(64, millimetres ? 'b' : 'a'), 137}}, {product}};
}

TEST(BimTakeoff, CountsEachSourceStepOnceAndKeepsGrossAndNetSeparate) {
  std::array sources{Wall("east"), Wall("west", true)};
  sources[0].products.push_back(sources[0].products.front());
  const auto net = ComputeBimTakeoff(kNet, sources);
  EXPECT_EQ(net.coverage.included, 2u);
  EXPECT_DOUBLE_EQ(net.total, 4.0);
  ASSERT_EQ(net.groups.size(), 1u);
  EXPECT_EQ(net.groups.front().key, "IFCWALL");
  EXPECT_DOUBLE_EQ(net.groups.front().total, 4.0);
  ASSERT_EQ(net.groups.front().contributions.size(), 2u);
  const auto& row = net.contributions.at(net.groups.front().contributions.back());
  ASSERT_TRUE(row.quantity);
  EXPECT_EQ(row.product.sourceKey, "west");
  EXPECT_EQ(row.quantity->originalUnit, "mm3");
  EXPECT_EQ(row.quantity->originalValue, "2000000000.");
  EXPECT_EQ(row.quantity->canonicalValue, 2.);
  auto gross = kNet;
  gross.name = "GrossVolume";
  gross.grouping = Group::Source;
  const auto other = ComputeBimTakeoff(gross, sources);
  EXPECT_DOUBLE_EQ(other.total, 4.8);
  ASSERT_EQ(other.groups.size(), 2u);
  EXPECT_TRUE(other.contributions.back().quantity->explicitUnit);
  EXPECT_STREQ(BimTakeoffUnit(Kind::Length), "m");
  EXPECT_STREQ(BimTakeoffUnit(Kind::Area), "m2");
  EXPECT_STREQ(BimTakeoffUnit(Kind::Volume), "m3");
  EXPECT_STREQ(BimTakeoffUnit(Kind::Count), "count");
}

TEST(BimTakeoff, DistinguishesMissingInvalidAndZeroWithNoEstimateFallback) {
  std::array sources{Wall("a"), Wall("b"), Wall("c"), Wall("d"), Wall("e"), Wall("f")};
  sources[0].products[0].quantities[0].set = "Qto_Other";
  sources[1].products[0].quantities[0].name = "netvolume";
  sources[2].products[0].quantities[0].kind = Kind::Area;
  auto& invalid = sources[3].products[0].quantities[0];
  invalid.canonicalValue.reset();
  invalid.diagnostic = "Unsupported project unit";
  auto& duplicate = sources[4].products[0].quantities;
  duplicate.push_back(duplicate.front());
  sources[5].products[0].quantities[0].canonicalValue = std::numeric_limits<double>::infinity();
  const auto result = ComputeBimTakeoff(kNet, sources);
  EXPECT_EQ(result.coverage.missing, 2u);
  EXPECT_EQ(result.coverage.invalid, 4u);
  EXPECT_EQ(result.coverage.included, 0u);
  EXPECT_EQ(result.contributions.at(3).diagnostic, invalid.diagnostic);
  const auto report = Json::parse(ExportBimTakeoffJson(result));
  EXPECT_TRUE(report.at("canonicalTotal").is_null());
  EXPECT_TRUE(report.at("groups").at(0).at("canonicalTotal").is_null());
  for (const auto& row : report.at("contributions")) EXPECT_TRUE(row.at("canonicalValue").is_null());
  sources[5].products[0].quantities[0].canonicalValue = 0;
  const auto withZero = ComputeBimTakeoff(kNet, sources);
  EXPECT_EQ(withZero.coverage.included, 1u);
  EXPECT_EQ(Json::parse(ExportBimTakeoffJson(withZero)).at("canonicalTotal"), 0.);
}

TEST(BimTakeoff, CombinesSelectedScopeWithCaseInsensitiveProductSearch) {
  std::array sources{Wall("first"), Wall("second")};
  auto query = kNet;
  query.grouping = Group::Type;
  query.filter = "WeSt";
  query.selected = {{"second", "#40", sources.back().products[0].guid}};
  query.selected.push_back(query.selected.front());
  const auto table = ComputeBimTakeoff(query, sources);
  EXPECT_EQ(table.coverage.included, 1u);
  EXPECT_EQ(table.coverage.excluded, 1u);
  EXPECT_EQ(table.record.definition.selected.size(), 1u);
  ASSERT_EQ(table.record.occurrences.size(), 1u);
  EXPECT_EQ(table.record.occurrences.front().sourceKey, "second");
  EXPECT_EQ(table.groups.at(0).key, "Partition 200");
  query.grouping = Group::Storey;
  query.filter = "01";
  EXPECT_EQ(ComputeBimTakeoff(query, sources).groups.at(0).key, "Level 01");
  query.filter = "Level 02";
  const auto none = ComputeBimTakeoff(query, sources);
  EXPECT_EQ(none.coverage.excluded, 2u);
  EXPECT_TRUE(none.groups.empty());
}

TEST(BimTakeoff, DetectsRevisionsIndependentlyOfOrderAndRebindsOnlyUniqueGlobalIds) {
  std::array sources{Wall("a"), Wall("b", true)};
  auto query = kNet;
  query.selected = {{"a", "#40", sources[0].products[0].guid}};
  const auto prior = ComputeBimTakeoff(query, sources).record;
  std::array revisions{sources[1].revision, sources[0].revision};
  EXPECT_FALSE(BimTakeoffStale(prior, revisions));
  EXPECT_TRUE(BimTakeoffStale(prior, std::span(revisions).first(1)));
  ++sources[0].revision.fingerprint.byteSize;
  revisions[1] = sources[0].revision;
  EXPECT_TRUE(BimTakeoffStale(prior, revisions));
  auto& live = sources[0].products;
  live[0].sourceId = "#98";
  const auto moved = ComputeBimTakeoff(query, sources, &prior);
  EXPECT_EQ(moved.coverage.included, 1u);
  EXPECT_EQ(moved.record.definition.selected.at(0).sourceId, "#98");
  EXPECT_FALSE(BimTakeoffStale(moved.record, revisions));
  EXPECT_EQ(ComputeBimTakeoff(moved.record.definition, sources, &moved.record).record, moved.record);
  live.push_back(live.front());
  live[1].sourceId = "#40";
  const auto ambiguous = ComputeBimTakeoff(query, sources, &prior);
  EXPECT_EQ(ambiguous.coverage.unresolved, 1u);
  EXPECT_EQ(ambiguous.coverage.included, 0u);
  EXPECT_EQ(ambiguous.coverage.excluded, 3u);
  EXPECT_EQ(ambiguous.record.unresolved, prior.occurrences);
  EXPECT_EQ(ComputeBimTakeoff(query, sources, &ambiguous.record).record, ambiguous.record);
  auto edited = query;
  edited.grouping = Group::Type;
  edited.filter = "west";
  const auto filtered = ComputeBimTakeoff(edited, sources, &ambiguous.record);
  EXPECT_EQ(filtered.coverage.included, 0u);
  EXPECT_EQ(filtered.record.unresolved, prior.occurrences);
  edited.selected.push_back({"b", "#40", sources[1].products[0].guid});
  const auto extended = ComputeBimTakeoff(edited, sources, &filtered.record);
  EXPECT_EQ(extended.coverage.included, 1u);
  EXPECT_EQ(extended.record.unresolved, prior.occurrences);
  EXPECT_EQ(extended.record.occurrences.at(0).sourceKey, "b");
  live.clear();
  const auto deleted = ComputeBimTakeoff(query, sources, &prior);
  EXPECT_EQ(deleted.record.unresolved, prior.occurrences);
  EXPECT_EQ(ComputeBimTakeoff(query, {}, &deleted.record).record.unresolved, prior.occurrences);
}

TEST(BimTakeoff, CarriesUnidentifiedOldReferencesSeparatelyFromCurrentProducts) {
  std::array sources{Wall("original")};
  sources[0].products[0].guid.clear();
  const auto before = ComputeBimTakeoff(kNet, sources).record;
  sources[0].revision.fingerprint.digest.front() = 'd';
  const auto current = ComputeBimTakeoff(kNet, sources, &before);
  EXPECT_EQ(current.coverage.included, 1u);
  EXPECT_EQ(current.coverage.unresolved, 1u);
  EXPECT_EQ(current.record.unresolved, before.occurrences);
  EXPECT_EQ(ComputeBimTakeoff(kNet, sources, &current.record).record, current.record);
  auto changed = kNet;
  changed.name = "GrossVolume";
  EXPECT_EQ(ComputeBimTakeoff(changed, sources, &before).coverage.unresolved, 0u);
}

TEST(BimTakeoff, RejectsInvalidInputsOverflowAndCancellation) {
  std::array sources{Wall("same"), Wall("same")};
  EXPECT_THROW((void)ComputeBimTakeoff(kNet, sources), std::invalid_argument);
  sources[1].revision.sourceKey = "other";
  for (auto& source : sources)
    source.products[0].quantities[0].canonicalValue = std::numeric_limits<double>::max();
  EXPECT_THROW((void)ComputeBimTakeoff(kNet, sources), std::overflow_error);
  std::stop_source cancellation;
  cancellation.request_stop();
  EXPECT_THROW((void)ComputeBimTakeoff(kNet, sources, nullptr, cancellation.get_token()), ModelImportCancelled);
}

// Decode independently, including RFC 4180 escaped quotes and embedded newlines.
std::vector<std::vector<std::string>> ParseCsv(std::string_view text) {
  std::vector<std::vector<std::string>> rows;
  std::vector<std::string> row;
  std::string field;
  bool quoted = false;
  for (size_t i = 0; i < text.size(); ++i) {
    const auto c = text[i];
    if (c == '"') {
      if (quoted && i + 1 < text.size() && text[i + 1] == '"') {
        field += '"';
        ++i;
      } else quoted = !quoted;
    } else if (!quoted && (c == ',' || c == '\n')) {
      row.push_back(field);
      field.clear();
      if (c == '\n') {
        if (!rows.empty()) EXPECT_EQ(row.size(), rows.front().size());
        rows.push_back(row);
        row.clear();
      }
    } else if (quoted || c != '\r') field += c;
  }
  EXPECT_FALSE(quoted);
  EXPECT_TRUE(row.empty());
  return rows;
}

TEST(BimTakeoff, ReconstructsTotalsFromUnroundedCsvAndJsonContributions) {
  std::array sources{Wall("a"), Wall("b", true), Wall("c")};
  auto& product = sources[0].products[0];
  product.quantities.front().canonicalValue = 2.123456789012345;
  product.quantities.front().originalValue = "2.123456789012345";
  product.name = "=SUM(1,2)\n\"West\"";
  sources[2].products[0].quantities.clear();
  auto query = kNet;
  query.filter = "wall";
  const auto table = ComputeBimTakeoff(query, sources);
  const auto report = Json::parse(ExportBimTakeoffJson(table));
  EXPECT_EQ(report.at("definition").at("filter"), query.filter);
  EXPECT_EQ(report.at("definition").at("grouping"), "class");
  EXPECT_EQ(report.at("sources").at(1).at("fingerprint").at("sha256"), sources[1].revision.fingerprint.digest);
  EXPECT_EQ(report.at("displayUnit"), "m3");
  EXPECT_EQ(report.at("canonicalUnit"), "m3");
  EXPECT_EQ(report.at("coverage").at("missing"), 1u);
  EXPECT_EQ(report.at("contributions").at(0).at("name"), product.name);
  double jsonTotal = 0;
  for (const auto& index : report.at("groups").at(0).at("contributions")) {
    const auto& row = report.at("contributions").at(index.get<size_t>());
    if (row.at("status") == "included") jsonTotal += row.at("canonicalValue").get<double>();
    else EXPECT_TRUE(row.at("canonicalValue").is_null());
  }
  EXPECT_NEAR(jsonTotal, table.total, report.at("absoluteTolerance").get<double>());
  EXPECT_DOUBLE_EQ(jsonTotal, report.at("canonicalTotal").get<double>());
  EXPECT_DOUBLE_EQ(jsonTotal, report.at("groups").at(0).at("canonicalTotal").get<double>());

  const auto csv = ParseCsv(ExportBimTakeoffCsv(table));
  ASSERT_EQ(csv.size(), 6u);
  const auto column = [&](std::string_view key) {
    const auto it = std::ranges::find(csv.front(), key);
    return static_cast<size_t>(it - csv.front().begin());
  };
  EXPECT_EQ(Json::parse(csv[1].at(column("definition"))), report.at("definition"));
  EXPECT_EQ(Json::parse(csv[1].at(column("sources"))), report.at("sources"));
  EXPECT_EQ(csv[1].at(column("missing")), "1");
  EXPECT_EQ(csv[3].at(column("name")), "'" + product.name);
  EXPECT_EQ(csv[4].at(column("originalUnit")), "mm3");
  double csvTotal = 0;
  for (const auto& row : csv) {
    if (row.front() != "contribution") continue;
    const auto& value = row.at(column("canonicalValue"));
    if (row.at(column("status")) == "included") csvTotal += std::stod(value);
    else EXPECT_TRUE(value.empty());
  }
  EXPECT_DOUBLE_EQ(csvTotal, table.total);
  EXPECT_DOUBLE_EQ(csvTotal, std::stod(csv[1].at(column("canonicalTotal"))));
  EXPECT_DOUBLE_EQ(csvTotal, std::stod(csv[2].at(column("canonicalTotal"))));
}

TEST(BimTakeoff, PublishesCompleteFilesWithoutOverwritingExistingEvidence) {
  namespace fs = std::filesystem;
  const auto serial = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto directory = fs::temp_directory_path() / ("takeoff-" + std::to_string(serial));
  ASSERT_TRUE(fs::create_directory(directory));
  auto table = ComputeBimTakeoff(kNet, std::array{Wall("west")});
  for (const bool csv : {false, true}) {
    const auto file = directory / (csv ? "report.csv" : "report.json");
    SaveBimTakeoff(file, table, csv);
    EXPECT_THROW(SaveBimTakeoff(file, table, csv), std::runtime_error);
    EXPECT_THROW(SaveBimTakeoff(file, table, !csv), std::invalid_argument);
    std::ifstream input(file, std::ios::binary);
    const std::string actual{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    EXPECT_EQ(actual, csv ? ExportBimTakeoffCsv(table) : ExportBimTakeoffJson(table));
    input.close();
    EXPECT_TRUE(fs::remove(file));
  }
  table.record.revisions.front().fingerprint = {};
  EXPECT_THROW(SaveBimTakeoff(directory / "unverified.csv", table, true), std::invalid_argument);
  EXPECT_THROW(SaveBimTakeoff(directory / "unverified.json", table, false), std::invalid_argument);
  EXPECT_TRUE(fs::is_empty(directory));
  EXPECT_TRUE(fs::remove(directory));
}

} // namespace
} // namespace container::util
