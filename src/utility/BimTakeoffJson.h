#pragma once

// Private wire contract shared by the review and federation documents.
#include "Container/utility/BimTakeoff.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>

namespace container::util::takeoff_json {

using Json = nlohmann::json;
inline constexpr std::array<std::string_view, 4> kinds{"length", "area", "volume", "count"};
inline constexpr std::array<std::string_view, 4> groupings{"source", "class", "type", "storey"};

inline void require(bool condition, const char* message) {
  if (!condition) throw std::invalid_argument(std::string("IFC takeoff: ") + message);
}

inline bool validText(std::string_view text, size_t limit, bool allowEmpty = false) {
  return (allowEmpty || !text.empty()) && text.size() <= limit &&
      std::ranges::none_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

inline void validate(const BimTakeoffRecord& record) {
  const auto& definition = record.definition;
  require(validText(definition.set, 4096) && validText(definition.name, 4096) &&
          validText(definition.filter, 4096, true), "invalid quantity set, name or product filter");
  require(static_cast<size_t>(definition.kind) < kinds.size() &&
          static_cast<size_t>(definition.grouping) < groupings.size(), "invalid quantity kind or grouping");
  require(!record.revisions.empty() || !record.unresolved.empty(), "missing input revisions");
  std::set<std::string_view> sources;
  for (const auto& revision : record.revisions) {
    require(validText(revision.sourceKey, 128) && sources.insert(revision.sourceKey).second,
            "expected unique source keys");
    const auto& fingerprint = revision.fingerprint;
    require(fingerprint.byteSize && fingerprint.digest.size() == 64 &&
            fingerprint.digest.find_first_not_of("0123456789abcdef") == std::string::npos,
            "expected nonempty input with a lowercase SHA-256 digest");
  }
  // Only current products require a recorded input. The live document may have
  // relinked or removed any source since the last computation. Even an identical
  // STEP id can now refer to another product, so retain unresolved rows separately.
  const auto check = [&](const auto& products, bool current) {
    std::set<std::tuple<std::string_view, std::string_view, std::string_view>> seen;
    for (const auto& product : products) {
      const auto& id = product.sourceId;
      require(validText(product.sourceKey, 128) && (!current || sources.contains(product.sourceKey)),
              "invalid occurrence source key or missing input revision");
      require(id.size() > 1 && id.size() <= 1024 && id.front() == '#' &&
              id.find_first_not_of("0123456789", 1) == std::string::npos &&
              validText(product.guid, 1024, true), "invalid STEP occurrence or GlobalId");
      // One STEP id names one current entity. Historical entries can refer
      // to different entities that used that number in different revisions.
      const std::string_view guid = current ? std::string_view{} : product.guid;
      require(seen.emplace(product.sourceKey, id, guid).second, "duplicate occurrence");
    }
  };
  check(definition.selected, false);
  check(record.occurrences, true);
  check(record.unresolved, false);
}

inline void fields(const Json& value, size_t count) {
  require(value.is_object() && value.size() == count, "unexpected fields");
}

template <typename Enum>
Enum readEnum(const Json& value, const auto& names) {
  const auto found = std::ranges::find(names, value.get_ref<const std::string&>());
  require(found != names.end(), "unknown quantity kind or grouping");
  return static_cast<Enum>(found - names.begin());
}

inline std::vector<BimTakeoffOccurrence> readProducts(const Json& rows) {
  require(rows.is_array(), "expected an occurrence array");
  std::vector<BimTakeoffOccurrence> result;
  for (const auto& row : rows) {
    fields(row, 3);
    result.push_back({row.at("sourceKey").get<std::string>(), row.at("sourceId").get<std::string>(),
                      row.at("guid").get<std::string>()});
  }
  return result;
}

inline BimTakeoffRecord read(const Json& value) {
  fields(value, 4);
  const auto& definition = value.at("definition");
  fields(definition, 6);
  BimTakeoffRecord record;
  record.definition = {.set = definition.at("set").get<std::string>(),
                       .name = definition.at("name").get<std::string>(),
                       .kind = readEnum<BimQuantityKind>(definition.at("kind"), kinds),
                       .grouping = readEnum<BimTakeoffGrouping>(definition.at("grouping"), groupings),
                       .filter = definition.at("filter").get<std::string>(),
                       .selected = readProducts(definition.at("selected"))};
  const auto& revisions = value.at("revisions");
  require(revisions.is_array(), "expected an input revision array");
  for (const auto& revision : revisions) {
    fields(revision, 2);
    const auto& fingerprint = revision.at("fingerprint");
    fields(fingerprint, 2);
    require(fingerprint.at("byteSize").is_number_unsigned(), "expected an unsigned file size");
    record.revisions.push_back({revision.at("sourceKey").get<std::string>(),
        {fingerprint.at("sha256").get<std::string>(), fingerprint.at("byteSize").get<uint64_t>()}});
  }
  record.occurrences = readProducts(value.at("occurrences"));
  record.unresolved = readProducts(value.at("unresolved"));
  return record;
}

inline Json writeProducts(const std::vector<BimTakeoffOccurrence>& products) {
  auto rows = Json::array();
  for (const auto& product : products)
    rows.push_back({{"sourceKey", product.sourceKey}, {"sourceId", product.sourceId}, {"guid", product.guid}});
  return rows;
}

inline Json writeDefinition(const BimTakeoffDefinition& def) {
  Json result{{"set", def.set}, {"name", def.name}, {"kind", kinds.at(static_cast<size_t>(def.kind))},
              {"grouping", groupings.at(static_cast<size_t>(def.grouping))}, {"filter", def.filter}};
  result["selected"] = writeProducts(def.selected);
  return result;
}

inline Json writeRevisions(const std::vector<BimTakeoffRevision>& inputs) {
  auto revisions = Json::array();
  for (const auto& revision : inputs)
    revisions.push_back({{"sourceKey", revision.sourceKey},
                         {"fingerprint", {{"sha256", revision.fingerprint.digest},
                                          {"byteSize", revision.fingerprint.byteSize}}}});
  return revisions;
}

// Both document writers call validate() before serialization.
inline Json write(const BimTakeoffRecord& record) {
  Json result;
  result["definition"] = writeDefinition(record.definition);
  result["revisions"] = writeRevisions(record.revisions);
  result["occurrences"] = writeProducts(record.occurrences);
  result["unresolved"] = writeProducts(record.unresolved);
  return result;
}

} // namespace container::util::takeoff_json
