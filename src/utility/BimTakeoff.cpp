#include "Container/utility/BimTakeoff.h"

#include "BimTakeoffJson.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

using Kind = BimQuantityKind;
using Grouping = BimTakeoffGrouping;
using Status = BimTakeoffStatus;
using Ref = BimTakeoffOccurrence;
using Json = nlohmann::json;
using Key = std::pair<std::string_view, std::string_view>;
using Identity = std::tuple<std::string_view, std::string_view, std::string_view>;

Identity Id(const Ref& ref) { return {ref.sourceKey, ref.sourceId, ref.guid}; }

std::string GroupKey(Grouping grouping, const BimTakeoffContribution& row) {
  switch (grouping) {
  case Grouping::Source: return row.product.sourceKey;
  case Grouping::Class: return row.ifcClass;
  case Grouping::Type: return row.type;
  case Grouping::Storey: return row.storey;
  }
  throw std::invalid_argument("Unknown takeoff grouping.");
}

char Lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool Matches(const BimTakeoffContribution& row, std::string_view filter) {
  if (filter.empty()) return true;
  for (const auto* field : {&row.product.sourceKey, &row.product.sourceId, &row.product.guid,
                            &row.ifcClass, &row.type, &row.storey, &row.name}) {
    if (std::search(field->begin(), field->end(), filter.begin(), filter.end(),
                    [](char a, char b) { return Lower(a) == Lower(b); }) != field->end()) return true;
  }
  return false;
}

void Evaluate(BimTakeoffContribution& row, const BimTakeoffDefinition& definition,
              const IfcQuantityProduct& product) {
  for (const auto& quantity : product.quantities) {
    if (quantity.set != definition.set || quantity.name != definition.name) continue;
    if (row.quantity) {
      row.quantity.reset();
      row.status = Status::Invalid;
      row.diagnostic = "Multiple authored quantities have the selected set and name.";
      return;
    }
    row.quantity = quantity;
  }
  if (!row.quantity) {
    row.status = Status::Missing;
    row.diagnostic = "No authored quantity with the selected set and name.";
    return;
  }
  const auto& q = *row.quantity;
  row.status = Status::Invalid;
  if (q.kind != definition.kind) row.diagnostic = "The authored quantity has a different dimension.";
  else if (!q.diagnostic.empty()) row.diagnostic = q.diagnostic;
  else if (!q.canonicalValue || !std::isfinite(*q.canonicalValue) || *q.canonicalValue < 0)
    row.diagnostic = "The canonical quantity is unavailable or invalid.";
  else row.status = Status::Included;
}

void Count(BimTakeoffCoverage& coverage, Status status) {
  switch (status) {
  case Status::Included: ++coverage.included; break;
  case Status::Missing: ++coverage.missing; break;
  case Status::Invalid: ++coverage.invalid; break;
  case Status::Excluded: ++coverage.excluded; break;
  case Status::Unresolved: ++coverage.unresolved; break;
  }
}

// Keep small contributions when the same scope also contains very large products.
struct Sum {
  double total{}, correction{};
  void add(double value) {
    const double next = total + value;
    if (!std::isfinite(next)) throw std::overflow_error("The takeoff total exceeds the numeric range.");
    correction += total >= value ? (total - next) + value : (value - next) + total;
    total = next;
  }
  double result() const {
    if (!std::isfinite(total + correction)) throw std::overflow_error("The takeoff total exceeds the numeric range.");
    return total + correction;
  }
};

void Aggregate(BimTakeoffResult& result, std::stop_token stop) {
  Sum total;
  struct Bucket {
    BimTakeoffGroup group;
    Sum sum;
  };
  std::map<std::string, Bucket> buckets;
  for (size_t i = 0; i < result.contributions.size(); ++i) {
    checkModelImportCancellation(stop);
    auto& row = result.contributions[i];
    Count(result.coverage, row.status);
    row.group = GroupKey(result.record.definition.grouping, row);
    if (row.status == Status::Excluded) continue;
    auto& bucket = buckets[row.group];
    Count(bucket.group.coverage, row.status);
    bucket.group.contributions.push_back(i);
    if (row.status == Status::Included) {
      total.add(*row.quantity->canonicalValue);
      bucket.sum.add(*row.quantity->canonicalValue);
    }
  }
  result.total = total.result();
  for (auto& [key, bucket] : buckets) {
    bucket.group.key = key;
    bucket.group.total = bucket.sum.result();
    result.groups.push_back(std::move(bucket.group));
  }
}

} // namespace

const char* BimTakeoffUnit(Kind kind) {
  switch (kind) {
  case Kind::Length: return "m";
  case Kind::Area: return "m2";
  case Kind::Volume: return "m3";
  case Kind::Count: return "count";
  }
  throw std::invalid_argument("Unknown quantity kind.");
}

const char* BimTakeoffStatusName(Status status) {
  switch (status) {
  case Status::Included: return "included";
  case Status::Missing: return "missing";
  case Status::Invalid: return "invalid";
  case Status::Excluded: return "excluded";
  case Status::Unresolved: return "unresolved";
  }
  throw std::invalid_argument("Unknown takeoff status.");
}

void ValidateBimTakeoffRecord(const BimTakeoffRecord& record) {
  takeoff_json::validate(record);
}

bool BimTakeoffStale(const BimTakeoffRecord& record, std::span<const BimTakeoffRevision> revisions) {
  if (record.revisions.size() != revisions.size()) return true;
  std::map<std::string_view, const ContentFingerprint*> current;
  for (const auto& revision : revisions) current.emplace(revision.sourceKey, &revision.fingerprint);
  for (const auto& old : record.revisions) {
    const auto match = current.find(old.sourceKey);
    if (match == current.end() || *match->second != old.fingerprint) return true;
    current.erase(match);
  }
  return false;
}

BimTakeoffResult ComputeBimTakeoff(const BimTakeoffDefinition& definition,
    std::span<const BimTakeoffSource> sources, const BimTakeoffRecord* previous, std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (definition.set.empty() || definition.name.empty())
    throw std::invalid_argument("Choose an authored quantity set and name.");
  const bool sameDefinition = previous && previous->definition == definition;
  BimTakeoffResult result;
  auto& record = result.record;
  record.definition = definition;
  record.definition.selected.clear();
  std::map<std::string_view, const ContentFingerprint*> current, saved;
  std::map<Key, const IfcQuantityProduct*> byStep, byGuid;
  for (const auto& source : sources) {
    const auto& revision = source.revision;
    if (revision.sourceKey.empty() || !current.emplace(revision.sourceKey, &revision.fingerprint).second)
      throw std::invalid_argument("Every IFC source must have a distinct nonempty key.");
    record.revisions.push_back(revision);
    for (const auto& product : source.products) {
      checkModelImportCancellation(stop);
      if (product.sourceId.empty()) throw std::invalid_argument("An IFC product has no STEP identity.");
      const auto [step, inserted] = byStep.emplace(Key{revision.sourceKey, product.sourceId}, &product);
      if (!inserted) {
        if (step->second->guid != product.guid)
          throw std::invalid_argument("Different products share a STEP identity in the same source.");
        continue;
      }
      if (!product.guid.empty()) {
        const auto [guid, unique] = byGuid.emplace(Key{revision.sourceKey, product.guid}, &product);
        if (!unique) guid->second = nullptr;
      }
    }
  }

  // STEP numbers only identify occurrences within one revision. Across revisions
  // the same GUID must identify exactly one product on both sides of the match.
  std::set<Identity> priorSelection, unresolved, recorded;
  std::map<Key, std::string_view> oldSteps;
  if (sameDefinition || (previous && !definition.selected.empty())) {
    for (const auto& revision : previous->revisions) saved.emplace(revision.sourceKey, &revision.fingerprint);
    for (const auto& ref : previous->definition.selected) priorSelection.insert(Id(ref));
    for (const auto& ref : previous->unresolved) unresolved.insert(Id(ref));
    for (const auto* refs : {&previous->occurrences, &previous->unresolved, &previous->definition.selected}) {
      for (const auto& ref : *refs) {
        checkModelImportCancellation(stop);
        const auto [it, unique] = oldSteps.emplace(Key{ref.sourceKey, ref.guid}, ref.sourceId);
        if (!unique && it->second != ref.sourceId) it->second = {};
      }
    }
  }
  enum class Origin { New, Verified, Unresolved };
  auto resolve = [&](const Ref& ref, Origin origin) -> const IfcQuantityProduct* {
    checkModelImportCancellation(stop);
    const auto now = current.find(ref.sourceKey);
    if (now == current.end()) return nullptr;
    const auto old = saved.find(ref.sourceKey);
    if (origin == Origin::New || (origin == Origin::Verified && old != saved.end() && *old->second == *now->second)) {
      const auto found = byStep.find({ref.sourceKey, ref.sourceId});
      return found != byStep.end() && found->second->guid == ref.guid ? found->second : nullptr;
    }
    const Key key{ref.sourceKey, ref.guid};
    if (ref.guid.empty() || oldSteps.at(key).empty()) return nullptr;
    const auto found = byGuid.find(key);
    return found == byGuid.end() ? nullptr : found->second;
  };
  auto retain = [&](const Ref& ref) {
    if (!recorded.insert(Id(ref)).second) return;
    record.unresolved.push_back(ref);
    result.contributions.push_back({.product = ref, .status = Status::Unresolved,
        .diagnostic = current.contains(ref.sourceKey) ? "No unique match for the saved IFC occurrence."
                                                     : "The saved IFC source is unavailable."});
  };
  std::set<Key> selected;
  for (const auto& ref : definition.selected) {
    // Editing a filter, regrouping or adding another product cannot turn an
    // old ambiguous selection into a fresh pick at a reused STEP number.
    const auto origin = !priorSelection.contains(Id(ref)) ? Origin::New :
        unresolved.contains(Id(ref)) ? Origin::Unresolved : Origin::Verified;
    if (const auto* product = resolve(ref, origin)) {
      if (selected.emplace(ref.sourceKey, product->sourceId).second)
        record.definition.selected.push_back({ref.sourceKey, product->sourceId, product->guid});
    } else if (!recorded.contains(Id(ref))) {
      retain(ref);
      record.definition.selected.push_back(ref);
    }
  }
  if (sameDefinition) {
    for (const auto& ref : previous->occurrences) if (!resolve(ref, Origin::Verified)) retain(ref);
    for (const auto& ref : previous->unresolved) if (!resolve(ref, Origin::Unresolved)) retain(ref);
  }
  if (current.empty() && record.unresolved.empty())
    throw std::invalid_argument("A takeoff needs an IFC source or saved occurrence evidence.");

  for (const auto& [key, product] : byStep) {
    checkModelImportCancellation(stop);
    BimTakeoffContribution row{
        .product = {std::string(key.first), product->sourceId, product->guid},
        .ifcClass = product->ifcClass, .type = product->type, .storey = product->storey, .name = product->name};
    if ((!definition.selected.empty() && !selected.contains(key)) || !Matches(row, definition.filter)) {
      row.status = Status::Excluded;
      row.diagnostic = "Outside the selected scope or filter.";
    } else {
      record.occurrences.push_back(row.product);
      Evaluate(row, definition, *product);
    }
    result.contributions.push_back(std::move(row));
  }
  Aggregate(result, stop);
  return result;
}

namespace {

Json Coverage(const BimTakeoffCoverage& counts) {
  return {{"included", counts.included}, {"missing", counts.missing}, {"invalid", counts.invalid},
          {"excluded", counts.excluded}, {"unresolved", counts.unresolved}};
}

Json Summary(const BimTakeoffResult& result) {
  // Apply the same reference and fingerprint contract as a saved takeoff.
  ValidateBimTakeoffRecord(result.record);
  const auto& definition = result.record.definition;
  auto settings = takeoff_json::writeDefinition(definition);
  settings["scope"] = definition.selected.empty() ? "all" : "selected";
  const auto* unit = BimTakeoffUnit(definition.kind);
  return {{"schema", "container.bim-takeoff"}, {"version", 1},
          {"definition", std::move(settings)}, {"sources", takeoff_json::writeRevisions(result.record.revisions)},
          {"canonicalUnit", unit}, {"displayUnit", unit},
          {"absoluteTolerance", 1e-12}, {"relativeTolerance", 1e-12}, {"coverage", Coverage(result.coverage)},
          {"canonicalTotal", result.coverage.included ? Json(result.total) : Json(nullptr)}};
}

Json GroupRow(const BimTakeoffGroup& group) {
  return {{"group", group.key}, {"coverage", Coverage(group.coverage)},
          {"canonicalTotal", group.coverage.included ? Json(group.total) : Json(nullptr)}};
}

Json ContributionRow(const BimTakeoffContribution& row) {
  const auto value = row.status == Status::Included ? Json(row.quantity.value().canonicalValue.value()) : Json(nullptr);
  Json data{{"group", row.group}, {"status", BimTakeoffStatusName(row.status)}, {"diagnostic", row.diagnostic},
            {"sourceKey", row.product.sourceKey}, {"sourceId", row.product.sourceId}, {"guid", row.product.guid},
            {"ifcClass", row.ifcClass}, {"type", row.type}, {"storey", row.storey}, {"name", row.name},
            {"canonicalValue", value}};
  if (row.quantity) {
    const auto& q = *row.quantity;
    data.update(Json{{"set", q.set}, {"quantity", q.name}, {"kind", takeoff_json::kinds.at(static_cast<size_t>(q.kind))},
                     {"datatype", q.datatype}, {"originalValue", q.originalValue}, {"originalUnit", q.originalUnit},
                     {"explicitUnit", q.explicitUnit}});
  }
  return data;
}

void AppendCsvText(std::string& out, std::string_view text) {
  out.push_back('"');
  // Spreadsheet readers can evaluate formulas even inside quoted CSV cells.
  const auto first = text.find_first_not_of(" \t\r\n");
  if (first != text.npos && std::string_view("=+-@").find(text[first]) != text.npos) out.push_back('\'');
  for (const auto c : text) {
    if (c == '"') out.push_back('"');
    out.push_back(c);
  }
  out.push_back('"');
}

} // namespace

std::string ExportBimTakeoffJson(const BimTakeoffResult& result) {
  // Encode one row at a time so exporting a large model does not require
  // keeping a second object tree with all product metadata in memory.
  auto out = Summary(result).dump();
  out.pop_back();
  out += ",\"groups\":[";
  for (const auto& group : result.groups) {
    if (out.back() != '[') out.push_back(',');
    auto row = GroupRow(group);
    row["contributions"] = group.contributions;
    out += row.dump();
  }
  out += "],\"contributions\":[";
  for (const auto& contribution : result.contributions) {
    if (out.back() != '[') out.push_back(',');
    out += ContributionRow(contribution).dump();
  }
  out += "]}\n";
  return out;
}

std::string ExportBimTakeoffCsv(const BimTakeoffResult& result) {
  constexpr const char* columns[]{
      "schema", "version", "definition", "sources", "canonicalUnit", "displayUnit", "absoluteTolerance",
      "relativeTolerance", "canonicalTotal", "included", "missing", "invalid", "excluded", "unresolved",
      "group", "status", "diagnostic", "sourceKey", "sourceId", "guid", "ifcClass", "type", "storey", "name",
      "set", "quantity", "kind", "datatype", "originalValue", "originalUnit", "explicitUnit", "canonicalValue"};
  std::string out = "recordType";
  for (const auto* column : columns) out.append(",").append(column);
  out += "\r\n";
  auto append = [&](std::string_view type, Json data) {
    out += type;
    if (data.contains("coverage")) data.update(data.at("coverage"));
    for (const auto* column : columns) {
      out.push_back(',');
      const auto cell = data.find(column);
      if (cell == data.end() || cell->is_null()) continue;
      if (cell->is_string()) AppendCsvText(out, cell->get_ref<const std::string&>());
      else if (cell->is_structured()) AppendCsvText(out, cell->dump());
      else out += cell->dump();
    }
    out += "\r\n";
  };
  append("summary", Summary(result));
  for (const auto& group : result.groups) append("group", GroupRow(group));
  for (const auto& row : result.contributions) append("contribution", ContributionRow(row));
  return out;
}

void SaveBimTakeoff(const std::filesystem::path& path, const BimTakeoffResult& result, bool csv) {
  auto extension = path.extension().string();
  std::ranges::transform(extension, extension.begin(), Lower);
  if (extension != (csv ? ".csv" : ".json"))
    throw std::invalid_argument("Choose a destination matching the takeoff export format.");
  writeFileAtomically(path, csv ? ExportBimTakeoffCsv(result) : ExportBimTakeoffJson(result),
                      AtomicFilePublication::CreateNew);
}

} // namespace container::util
