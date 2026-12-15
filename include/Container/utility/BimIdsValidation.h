#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace container::util::ids {

enum class PropertyPresence { Value, Empty, Unsupported };

struct MeasureEvidence {
  std::string rawUnit;
  std::string unitSource;
  std::string canonicalUnit;
  std::optional<double> factor;
  std::optional<double> canonicalValue;
  std::string diagnostic;
  bool operator==(const MeasureEvidence&) const = default;
};

struct ModelProperty {
  std::string propertySet;
  std::string name;
  std::string value;
  std::string dataType;
  PropertyPresence presence{PropertyPresence::Value};
  std::optional<MeasureEvidence> measure;
};

struct ModelElement {
  std::string guid;
  std::string sourceId;
  std::string name;
  std::string entity;
  std::string predefinedType;
  std::vector<ModelProperty> properties;
  bool propertiesComplete{true};
  bool predefinedUserDefined{};
  bool predefinedTypeComplete{true};
};

struct ModelSource {
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  std::string ifcVersion;
  std::vector<ModelElement> elements;
  bool complete{true};
  // Empty means the input covers all entity classes in its IFC version.
  std::vector<std::string> supportedEntities;
};

enum class Outcome { Pass, Fail, InvalidIds, Unsupported };

struct NumericBound {
  std::string value;
  bool inclusive{};
};

struct NumericEvidence {
  std::string rawValue;
  std::string dataType;
  MeasureEvidence measure;
  std::optional<NumericBound> lower;
  std::optional<NumericBound> upper;
};

struct Finding {
  std::optional<size_t> requirementIndex;
  Outcome outcome{Outcome::Pass};
  std::string facet;
  std::string reason;
  std::string message;
  std::string guid;
  std::string sourceId;
  std::string elementName;
  std::string expected;
  std::string observed;
  std::optional<NumericEvidence> numeric;
};

struct SpecificationResult {
  size_t index{};
  std::string id;
  std::string name;
  Outcome outcome{Outcome::Pass};
  size_t applicableCount{};
  std::vector<Finding> findings;
};

struct Diagnostic {
  Outcome outcome{Outcome::InvalidIds};
  std::string reason;
  std::string message;
  int line{};
};

struct Report {
  Outcome outcome{Outcome::Pass};
  std::vector<SpecificationResult> specifications;
  std::vector<Diagnostic> diagnostics;
};

inline constexpr size_t kMaxIdsXmlBytes = 4 * 1024 * 1024;
inline constexpr size_t kMaxIdsModelElements = 250'000;
inline constexpr size_t kMaxIdsModelProperties = 4'000'000;

// Evaluates the supported IDS 1.0 subset, throwing on cooperative cancellation.
[[nodiscard]] Report Validate(std::string_view idsXml, const ModelSource& model,
                              std::stop_token stop = {});

} // namespace container::util::ids
