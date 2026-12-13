#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace container::util {

enum class BimQuantityKind { Length, Area, Volume, Count };
enum class BimTakeoffGrouping { Source, Class, Type, Storey };

struct IfcScalarQuantity {
  std::string set;
  std::string name;
  BimQuantityKind kind{};
  std::string datatype;
  std::string originalValue;
  std::string originalUnit;
  bool explicitUnit{};
  std::optional<double> canonicalValue;
  std::string diagnostic;
};

struct IfcQuantityProduct {
  std::string sourceId; // File-local STEP occurrence, e.g. #42
  std::string guid;
  std::string ifcClass;
  std::string type;
  std::string storey;
  std::string name;
  std::vector<IfcScalarQuantity> quantities;
};

struct BimTakeoffOccurrence {
  std::string sourceKey;
  std::string sourceId;
  std::string guid;
  bool operator==(const BimTakeoffOccurrence&) const = default;
};

struct BimTakeoffRevision {
  std::string sourceKey;
  ContentFingerprint fingerprint;
  bool operator==(const BimTakeoffRevision&) const = default;
};

struct BimTakeoffDefinition {
  std::string set;
  std::string name;
  BimQuantityKind kind{};
  BimTakeoffGrouping grouping{};
  std::string filter; // Case-insensitive product search
  std::vector<BimTakeoffOccurrence> selected; // Empty selects all
  bool operator==(const BimTakeoffDefinition&) const = default;
};

struct BimTakeoffRecord {
  BimTakeoffDefinition definition;
  std::vector<BimTakeoffRevision> revisions;
  std::vector<BimTakeoffOccurrence> occurrences; // Verified in-scope products
  std::vector<BimTakeoffOccurrence> unresolved; // Prior occurrences without a unique binding
  bool operator==(const BimTakeoffRecord&) const = default;
};

struct BimTakeoffSource {
  BimTakeoffRevision revision;
  std::vector<IfcQuantityProduct> products;
};

enum class BimTakeoffStatus { Included, Missing, Invalid, Excluded, Unresolved };
struct BimTakeoffContribution {
  BimTakeoffOccurrence product;
  std::string ifcClass;
  std::string type;
  std::string storey;
  std::string name;
  std::string group;
  BimTakeoffStatus status{};
  std::optional<IfcScalarQuantity> quantity;
  std::string diagnostic;
};
struct BimTakeoffCoverage {
  size_t included{}, missing{}, invalid{}, excluded{}, unresolved{};
};
struct BimTakeoffGroup {
  std::string key;
  double total{};
  BimTakeoffCoverage coverage;
  std::vector<size_t> contributions;
};
struct BimTakeoffResult {
  BimTakeoffRecord record;
  BimTakeoffCoverage coverage;
  double total{};
  std::vector<BimTakeoffContribution> contributions;
  std::vector<BimTakeoffGroup> groups;
};

[[nodiscard]] const char* BimTakeoffUnit(BimQuantityKind kind);
void ValidateBimTakeoffRecord(const BimTakeoffRecord& record);
[[nodiscard]] const char* BimTakeoffStatusName(BimTakeoffStatus status);
[[nodiscard]] bool BimTakeoffStale(const BimTakeoffRecord& record,
                                   std::span<const BimTakeoffRevision> revisions);
[[nodiscard]] BimTakeoffResult ComputeBimTakeoff(const BimTakeoffDefinition& definition,
    std::span<const BimTakeoffSource> sources, const BimTakeoffRecord* previous = nullptr,
    std::stop_token stop = {});
[[nodiscard]] std::string ExportBimTakeoffJson(const BimTakeoffResult& result);
[[nodiscard]] std::string ExportBimTakeoffCsv(const BimTakeoffResult& result);
void SaveBimTakeoff(const std::filesystem::path& path, const BimTakeoffResult& result, bool csv);

} // namespace container::util
