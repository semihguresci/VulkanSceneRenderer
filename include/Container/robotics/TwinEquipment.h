#pragma once

#include "Container/robotics/TwinTelemetry.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace container::robotics {

struct TwinEquipmentBinding {
  std::string source, channel, entityId, ifcGuid, name, unit;
  TwinMeasurementType type{TwinMeasurementType::Number};
  bool operator==(const TwinEquipmentBinding&) const = default;
};

struct TwinEquipmentBindings {
  std::string sourceNamespace;
  std::vector<TwinEquipmentBinding> bindings;
  bool operator==(const TwinEquipmentBindings&) const = default;
};

struct TwinEquipmentAsset {
  std::string entityId, ifcGuid;
};

struct TwinEquipmentResolution {
  enum class Status { Resolved, Unknown, Ambiguous, Mismatch };
  Status status{Status::Unknown};
  std::string entityId, ifcGuid, diagnostic;
};

// Resolves authored BIM identities independently of transient draw object IDs.
class TwinEquipmentCatalog {
public:
  explicit TwinEquipmentCatalog(const std::vector<TwinEquipmentAsset>& assets);

  // An authored occurrence ID takes precedence. If its optional GUID witness
  // differs or the occurrence is absent, any GUID candidate remains unresolved.
  [[nodiscard]] TwinEquipmentResolution resolve(const TwinEquipmentBinding& binding) const;

private:
  std::map<std::string, std::string, std::less<>> guidByEntity_;
  // An empty value marks an authored GUID shared by distinct occurrences.
  std::map<std::string, std::string, std::less<>> entityByGuid_;
};

void validateTwinEquipmentBindings(const TwinEquipmentBindings& bindings);
[[nodiscard]] TwinEquipmentBindings parseTwinEquipmentBindings(std::string_view json);
[[nodiscard]] TwinEquipmentBindings loadTwinEquipmentBindings(const std::filesystem::path& path);
[[nodiscard]] std::string serializeTwinEquipmentBindings(const TwinEquipmentBindings& bindings);

// Both timestamps must use the ingest session's configured clock domain.
struct TwinEquipmentObservation {
  std::string clockId;
  uint64_t receivedTimestampNanoseconds{}, timestampNanoseconds{};
  std::string source, channel;
  TwinMeasurementQuality quality{TwinMeasurementQuality::Good};
  TwinMeasurementValue value;
};

} // namespace container::robotics
