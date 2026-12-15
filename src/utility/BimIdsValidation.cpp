#include "Container/utility/BimIdsValidation.h"

#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <ranges>
#include <span>
#include <unordered_set>
#include <utility>

#include <tinyxml2.h>

namespace container::util::ids {
namespace {

using tinyxml2::XMLElement;

constexpr std::string_view kIds = "http://standards.buildingsmart.org/IDS";
constexpr std::string_view kXsd = "http://www.w3.org/2001/XMLSchema";
constexpr std::string_view kXsi = "http://www.w3.org/2001/XMLSchema-instance";
constexpr std::string_view kXml = "http://www.w3.org/XML/1998/namespace";
constexpr std::string_view kXmlns = "http://www.w3.org/2000/xmlns/";
constexpr size_t kMaxSpecifications = 256;
constexpr size_t kMaxFacets = 128;
constexpr size_t kMaxAlternatives = 128;
constexpr size_t kMaxTextBytes = 4096;
constexpr size_t kMaxFindings = 25'000;
constexpr size_t kMaxEvidenceBytes = 32 * 1024 * 1024;
constexpr size_t kMaxChecks = 20'000'000;

struct XmlError {
  Outcome outcome;
  std::string reason;
  std::string message;
  int line;
};

[[noreturn]] void invalid(const XMLElement& node, std::string message) {
  throw XmlError{Outcome::InvalidIds, "invalid-structure", std::move(message),
                 node.GetLineNum()};
}

[[noreturn]] void limit(std::string message, int line = 0) {
  throw XmlError{Outcome::Unsupported, "limit-exceeded", std::move(message), line};
}

[[nodiscard]] bool xmlSpace(char value) {
  return value == ' ' || value == '\r' || value == '\n' || value == '\t';
}

[[nodiscard]] std::string_view trim(std::string_view value) {
  while (!value.empty() && xmlSpace(value.front())) value.remove_prefix(1);
  while (!value.empty() && xmlSpace(value.back())) value.remove_suffix(1);
  return value;
}

[[nodiscard]] bool xmlCharacter(uint32_t point) {
  return point == 0x9 || point == 0xa || point == 0xd ||
         (point >= 0x20 && point <= 0xd7ff) ||
         (point >= 0xe000 && point <= 0xfffd) ||
         (point >= 0x10000 && point <= 0x10ffff);
}

[[nodiscard]] bool validXmlCharacters(std::string_view document, std::stop_token stop) {
  for (size_t offset = 0; offset < document.size();) {
    if ((offset & 255u) == 0u) checkModelImportCancellation(stop);
    const auto lead = static_cast<unsigned char>(document[offset++]);
    uint32_t point = lead;
    uint32_t minimum = 0;
    size_t continuations = 0;
    if (lead >= 0x80) {
      if (lead >= 0xc2 && lead <= 0xdf) {
        point = lead & 0x1f;
        minimum = 0x80;
        continuations = 1;
      } else if (lead >= 0xe0 && lead <= 0xef) {
        point = lead & 0xf;
        minimum = 0x800;
        continuations = 2;
      } else if (lead >= 0xf0 && lead <= 0xf4) {
        point = lead & 0x7;
        minimum = 0x10000;
        continuations = 3;
      } else {
        return false;
      }
    }
    if (continuations > document.size() - offset) return false;
    for (size_t index = 0; index < continuations; ++index) {
      const auto next = static_cast<unsigned char>(document[offset++]);
      if ((next & 0xc0) != 0x80) return false;
      point = (point << 6) | (next & 0x3f);
    }
    if (point < minimum || !xmlCharacter(point)) return false;
  }
  return true;
}

[[nodiscard]] bool validXmlReferences(std::string_view document, std::stop_token stop) {
  while (!document.empty()) {
    checkModelImportCancellation(stop);
    const size_t next = document.find_first_of("<&");
    if (next == std::string_view::npos) return true;
    document.remove_prefix(next);
    if (document.starts_with("<!--") || document.starts_with("<![CDATA[")) {
      const bool comment = document.starts_with("<!--");
      const auto end = document.find(comment ? "-->" : "]]>", comment ? 4 : 9);
      if (end == std::string_view::npos) return false;
      document.remove_prefix(end + 3);
      continue;
    }
    if (document.front() == '<') {
      document.remove_prefix(1);
      continue;
    }
    const size_t end = document.find(';');
    if (end == std::string_view::npos) return false;
    auto reference = document.substr(1, end - 1);
    if (reference.starts_with("#")) {
      reference.remove_prefix(1);
      const bool hex = reference.starts_with("x");
      if (hex) reference.remove_prefix(1);
      while (reference.size() > 1u && reference.starts_with("0")) reference.remove_prefix(1);
      uint32_t value{};
      const auto parsed = std::from_chars(reference.data(),
          reference.data() + reference.size(), value, hex ? 16 : 10);
      if (parsed.ec != std::errc{} || parsed.ptr != reference.data() + reference.size() ||
          !xmlCharacter(value)) return false;
    } else if (reference != "amp" && reference != "lt" && reference != "gt" &&
               reference != "apos" && reference != "quot") {
      return false;
    }
    document.remove_prefix(end + 1);
  }
  return true;
}

struct QualifiedName {
  std::string_view nameSpace;
  std::string_view local;
};

[[nodiscard]] QualifiedName resolveName(const XMLElement& node,
                                        std::string_view name,
                                        bool useDefault = true) {
  const auto colon = name.find(':');
  const auto local = colon == std::string_view::npos ? name : name.substr(colon + 1);
  if (local.empty() || local.contains(':') || colon == 0u)
    invalid(node, "Invalid XML qualified name.");
  if (colon == std::string_view::npos && !useDefault) return {{}, local};
  const auto prefix = colon == std::string_view::npos
      ? std::string_view{} : name.substr(0, colon);
  if (prefix == "xml") return {kXml, local};
  const std::string declaration = prefix.empty()
      ? "xmlns" : "xmlns:" + std::string(prefix);
  for (auto* ancestor = &node; ancestor; ) {
    if (const char* uri = ancestor->Attribute(declaration.c_str())) {
      if (*uri == '\0' && !prefix.empty()) invalid(node, "Empty XML namespace binding.");
      return {uri, local};
    }
    const auto* parent = ancestor->Parent();
    ancestor = parent ? parent->ToElement() : nullptr;
  }
  if (!prefix.empty()) invalid(node, "Undeclared XML namespace prefix.");
  return {{}, local};
}

[[nodiscard]] QualifiedName nameOf(const XMLElement& node) {
  return resolveName(node, node.Name());
}

void attributes(const XMLElement& node,
                std::initializer_list<std::string_view> allowed) {
  bool schemaLocationSeen = false;
  for (auto* attribute = node.FirstAttribute(); attribute; attribute = attribute->Next()) {
    const std::string_view key(attribute->Name());
    if (key == "xmlns" || key.starts_with("xmlns:")) {
      const bool isDefault = key == "xmlns";
      const auto prefix = isDefault ? std::string_view{} : key.substr(6);
      const std::string_view uri(attribute->Value());
      if ((!isDefault && (prefix.empty() || prefix.contains(':') || uri.empty())) ||
          prefix == "xmlns" || uri == kXmlns || (prefix == "xml") != (uri == kXml))
        invalid(node, "Invalid XML namespace declaration.");
      continue;
    }
    const auto name = resolveName(node, key, false);
    if (name.nameSpace == kXsi && name.local == "schemaLocation") {
      if (schemaLocationSeen) invalid(node, "Duplicate XML schema location attribute.");
      schemaLocationSeen = true;
      continue;
    }
    if (name.nameSpace.empty() && std::ranges::contains(allowed, name.local)) continue;
    invalid(node, "Unexpected XML attribute " + std::string(key) + ".");
  }
}

[[nodiscard]] std::string_view attribute(const XMLElement& node, const char* key,
                                         std::string_view fallback = {}) {
  const char* value = node.Attribute(key);
  const std::string_view result = value ? std::string_view(value) : fallback;
  if (result.size() > kMaxTextBytes)
    limit("An IDS attribute exceeds the supported text length.", node.GetLineNum());
  return result;
}

void containerContent(const XMLElement& node) {
  for (auto* child = node.FirstChild(); child; child = child->NextSibling()) {
    if (child->ToElement() || child->ToComment()) continue;
    if (const auto* text = child->ToText(); text && trim(text->Value()).empty()) continue;
    invalid(node, "Invalid non-element content inside " + std::string(node.Name()) + ".");
  }
}

[[nodiscard]] std::string plainText(const XMLElement& node) {
  std::string result;
  for (auto* child = node.FirstChild(); child; child = child->NextSibling()) {
    if (child->ToComment()) continue;
    const auto* text = child->ToText();
    if (!text) invalid(node, "Unexpected markup inside a scalar IDS value.");
    const std::string_view part(text->Value());
    if (part.size() > kMaxTextBytes - result.size())
      limit("An IDS value exceeds the supported text length.", node.GetLineNum());
    result += part;
  }
  return result;
}

struct ChildRule {
  std::string_view name;
  bool required{};
};

// IDS sequence elements each occur at most once unless parsed as a facet list.
[[nodiscard]] std::vector<const XMLElement*> sequence(
    const XMLElement& node, std::initializer_list<ChildRule> rules) {
  containerContent(node);
  auto* child = node.FirstChildElement();
  std::vector<const XMLElement*> result;
  result.reserve(rules.size());
  for (const auto& [expected, required] : rules) {
    const auto name = child ? nameOf(*child) : QualifiedName{};
    if (child && name.nameSpace == kIds && name.local == expected) {
      result.push_back(child);
      child = child->NextSiblingElement();
    } else {
      if (required)
        invalid(node, "Missing IDS " + std::string(expected) + " element or invalid order.");
      result.push_back(nullptr);
    }
  }
  if (child)
    invalid(*child, "Unexpected or duplicate element " + std::string(child->Name()) + ".");
  return result;
}

enum class BaseType { String, Boolean, Integer, Real, Other };

[[nodiscard]] bool geometricMeasure(std::string_view type) {
  return type == "IFCLENGTHMEASURE" || type == "IFCPOSITIVELENGTHMEASURE" ||
         type == "IFCNONNEGATIVELENGTHMEASURE" || type == "IFCAREAMEASURE" ||
         type == "IFCVOLUMEMEASURE";
}

[[nodiscard]] BaseType xmlBaseType(std::string_view base) {
  if (base == "string") return BaseType::String;
  if (base == "boolean") return BaseType::Boolean;
  if (base == "integer") return BaseType::Integer;
  if (base == "double") return BaseType::Real;
  return BaseType::Other;
}

[[nodiscard]] BaseType ifcBaseType(std::string_view type) {
  constexpr std::array strings{"IFCLABEL", "IFCTEXT", "IFCIDENTIFIER", "IFCURIREFERENCE",
      "IFCGLOBALLYUNIQUEID", "IFCDATE", "IFCTIME", "IFCDATETIME", "IFCDURATION",
      "IFCLOGICAL"};
  if (std::ranges::contains(strings, type) || type.ends_with("ENUM")) return BaseType::String;
  if (type == "IFCBOOLEAN") return BaseType::Boolean;
  if (type == "IFCINTEGER" || type == "IFCPOSITIVEINTEGER") return BaseType::Integer;
  if (type == "IFCREAL" || geometricMeasure(type)) return BaseType::Real;
  return BaseType::Other;
}

[[nodiscard]] bool upperIfcToken(std::string_view value) {
  return value.starts_with("IFC") && value.size() > 3 &&
         std::ranges::all_of(value, [](char ch) {
           return (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
         });
}

[[nodiscard]] std::optional<bool> readBoolean(std::string_view value, bool ifc) {
  if (value == "true" || value == "1" || (ifc && (value == "T" || value == ".T."))) return true;
  if (value == "false" || value == "0" || (ifc && (value == "F" || value == ".F."))) return false;
  return std::nullopt;
}

struct Integer {
  bool negative{};
  std::string_view digits;
  bool operator==(const Integer&) const = default;
};

[[nodiscard]] std::optional<Integer> readInteger(std::string_view value) {
  const bool negative = value.starts_with("-");
  if (negative || value.starts_with("+")) value.remove_prefix(1);
  if (value.empty() || !std::ranges::all_of(value, [](char ch) { return ch >= '0' && ch <= '9'; }))
    return std::nullopt;
  const auto magnitude = value.find_first_not_of('0');
  if (magnitude == std::string_view::npos) return Integer{false, value.substr(0, 1)};
  return Integer{negative, value.substr(magnitude)};
}

[[nodiscard]] std::optional<double> readReal(std::string_view value) {
  if (value.starts_with("+")) {
    value.remove_prefix(1);
    if (value.starts_with("-")) return std::nullopt;
  }
  if (value.empty()) return std::nullopt;
  double result{};
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !std::isfinite(result))
    return std::nullopt;
  return result;
}

[[nodiscard]] bool validLiteral(std::string_view value, BaseType type) {
  switch (type) {
  case BaseType::Boolean: return readBoolean(value, false).has_value();
  case BaseType::Integer: return readInteger(value).has_value();
  case BaseType::Real: return readReal(value).has_value();
  default: return true;
  }
}

// Work on validated decimal literals only. Integer comparison must preserve
// the full lexical precision, including values outside native integer ranges.
[[nodiscard]] int compareInteger(std::string_view lhs, std::string_view rhs) {
  const auto a = *readInteger(lhs);
  const auto b = *readInteger(rhs);
  if (a.negative != b.negative) return a.negative ? -1 : 1;
  const auto order = a.digits.size() == b.digits.size() ? a.digits <=> b.digits
                                                        : a.digits.size() <=> b.digits.size();
  if (order == 0) return 0;
  return (order < 0) != a.negative ? -1 : 1;
}

// Compare the source decimals at a tolerance edge. A pair of official IDS
// 1.0 examples differs by less than one binary64 ULP. A wider floating-point
// type is not portable (long double is binary64 on MSVC).
struct Decimal {
  std::string digits;
  int power{};
  int sign{1};

  explicit Decimal(std::string_view text) {
    if (text.front() == '-' || text.front() == '+') {
      if (text.front() == '-') sign = -1;
      text.remove_prefix(1);
    }
    const auto exp = text.find_first_of("eE");
    digits = text.substr(0, exp);
    if (const auto dot = digits.find('.'); dot != std::string::npos) {
      power = -static_cast<int>(digits.size() - dot - 1);
      digits.erase(dot, 1);
    }
    if (digits.find_first_not_of('0') == std::string::npos) {
      power = 0;
      return;
    }
    // Nonzero, finite double literals of bounded length have small exponents.
    if (exp != std::string_view::npos) {
      auto exponent = text.substr(exp + 1);
      if (exponent.starts_with('+')) exponent.remove_prefix(1);
      int value{};
      std::from_chars(exponent.data(), exponent.data() + exponent.size(), value);
      power += value;
    }
  }
};

// Keep the source digits through unit conversion. For example, 1999997 mm²
// is exactly 1.999997 m² at the tolerance boundary of a 2 m² minimum.
// Multiplying in binary64 first can place it just outside that boundary.
[[nodiscard]] std::string convertedDecimal(std::string_view input, double factor) {
  std::array<char, 64> buffer{};
  const auto text = std::to_chars(buffer.data(), buffer.data() + buffer.size(), factor,
                                  std::chars_format::scientific);
  if (text.ec != std::errc{}) return {};
  const Decimal scale(std::string_view(buffer.data(), text.ptr - buffer.data()));
  const Decimal value(input);
  std::string result;
  if (value.sign < 0) result += '-';
  if (scale.digits == "1") {
    result += value.digits;
  } else {
    // At most 17 digits in the positive scale. The full product is
    // bounded by the existing literal length and binary64 exponent range.
    std::vector<int> product(value.digits.size() + scale.digits.size());
    for (size_t i = 0; i < value.digits.size(); ++i)
      for (size_t j = 0; j < scale.digits.size(); ++j)
        product[i + j + 1] += (value.digits[i] - '0') * (scale.digits[j] - '0');
    for (size_t i = product.size() - 1; i > 0; --i) {
      product[i - 1] += product[i] / 10;
      product[i] %= 10;
    }
    for (int digit : product) result += static_cast<char>('0' + digit);
  }
  return result + "e" + std::to_string(value.power + scale.power);
}

[[nodiscard]] int decimalComparison(const Decimal& a, const Decimal& b, int edge) {
  // Sign of a - b - edge * (abs(b) + 1) * 10^-6, least significant
  // column first. The accumulator only ever holds four signed digits.
  const int origin = std::min({a.power, b.power - 6, -6});
  std::vector<int> columns(1 + std::max({a.power + int(a.digits.size()),
                                        b.power + int(b.digits.size()), 0}) - origin);
  const auto add = [&](const Decimal& term, int shift, int sign) {
    size_t i = term.power + shift - origin;
    for (const char digit : std::views::reverse(term.digits))
      columns[i++] += sign * (digit - '0');
  };
  add(a, 0, a.sign);
  add(b, 0, -b.sign);
  add(b, -6, -edge);
  columns[-6 - origin] -= edge;
  int carry = 0;
  bool nonzero = false;
  for (const int column : columns) {
    const int sum = column + carry;
    nonzero |= sum % 10 != 0;
    carry = sum < 0 ? (sum - 9) / 10 : sum / 10;
  }
  return carry < 0 ? -1 : nonzero ? 1 : 0;
}

[[nodiscard]] int compareNumeric(std::string_view actual, std::string_view expected,
                                 BaseType type, int edge = 0) {
  if (type == BaseType::Integer) return compareInteger(actual, expected);
  const double a = *readReal(actual);
  const double b = *readReal(expected);
  const double scale = std::abs(b) + 1.0;
  const double difference = (a - b) - edge * (scale * 1e-6);
  if (std::abs(difference) <= scale * (8.0 * std::numeric_limits<double>::epsilon()))
    return decimalComparison(Decimal(actual), Decimal(expected), edge);
  return difference < 0 ? -1 : 1;
}

struct Constraint {
  std::vector<std::string> alternatives;
  std::optional<BaseType> restrictionBase;
  std::optional<NumericBound> lower;
  std::optional<NumericBound> upper;

  [[nodiscard]] std::string describe() const {
    std::string result;
    for (const auto& value : alternatives) {
      if (!result.empty()) result += " | ";
      result += '"' + value + '"';
      if (result.size() > kMaxTextBytes) {
        result.resize(kMaxTextBytes);
        result += "...";
        break;
      }
    }
    if (lower || upper) {
      if (!result.empty()) result += " and ";
      result += lower && lower->inclusive ? "[" : "(";
      result += lower ? lower->value : "-inf";
      result += ", ";
      result += upper ? upper->value : "+inf";
      result += upper && upper->inclusive ? "]" : ")";
    }
    return result;
  }
};

enum class Cardinality { Required, Optional, Prohibited };

struct Facet {
  std::string kind;
  Cardinality cardinality{Cardinality::Required};
  Constraint name;
  std::optional<Constraint> predefinedType;
  std::optional<Constraint> propertySet;
  std::optional<Constraint> value;
  std::string dataType;
  std::string unsupported;
  int line{};
};

void markUnsupported(Facet& facet, std::string message) {
  if (facet.unsupported.empty()) facet.unsupported = std::move(message);
}

[[nodiscard]] bool nonFiniteLiteral(std::string_view value) {
  return value == "NaN" || value == "INF" || value == "+INF" || value == "-INF";
}

void addBound(const XMLElement& node, std::string_view name, Constraint& result, Facet& facet) {
  auto& bound = name.starts_with("min") ? result.lower : result.upper;
  if (bound) invalid(node, "Each end of a numeric range can have only one bound.");
  const auto base = *result.restrictionBase;
  if (base == BaseType::String || base == BaseType::Boolean)
    invalid(node, "Numeric bounds require an integer or double restriction.");
  const auto value = trim(attribute(node, "value"));
  if (base == BaseType::Real && nonFiniteLiteral(value))
    markUnsupported(facet, "Non-finite IDS numeric comparisons are unsupported.");
  else if (!validLiteral(value, base))
    invalid(node, "The bound is invalid for its XML Schema numeric type.");
  bound = NumericBound{std::string(value), name.ends_with("Inclusive")};
}

[[nodiscard]] Constraint constraint(const XMLElement& node, Facet& facet,
                                    BaseType expectedType) {
  attributes(node, {});
  containerContent(node);
  const auto* value = node.FirstChildElement();
  if (!value || value->NextSiblingElement())
    invalid(node, "An IDS constraint requires exactly one value or restriction.");
  const auto name = nameOf(*value);
  Constraint result;
  if (name.nameSpace == kIds && name.local == "simpleValue") {
    attributes(*value, {});
    result.alternatives.push_back(plainText(*value));
  } else if (name.nameSpace == kXsd && name.local == "restriction") {
    attributes(*value, {"base"});
    const auto baseName = resolveName(*value, attribute(*value, "base"));
    if (baseName.nameSpace != kXsd)
      invalid(*value, "The IDS restriction requires an XML Schema base type.");
    result.restrictionBase = xmlBaseType(baseName.local);
    if (*result.restrictionBase == BaseType::Other)
      markUnsupported(facet, "This XML Schema restriction base type is unsupported.");
    else if (expectedType != BaseType::Other && *result.restrictionBase != expectedType)
      invalid(*value, "The restriction base type does not match the constraint data type.");
    containerContent(*value);
    if (!value->FirstChildElement()) invalid(*value, "An empty restriction has no constraint.");
    for (const auto* part = value->FirstChildElement(); part; part = part->NextSiblingElement()) {
      constexpr std::array known{"enumeration", "pattern", "length", "minLength", "maxLength",
          "minInclusive", "maxInclusive", "minExclusive", "maxExclusive",
          "totalDigits", "fractionDigits", "whiteSpace"};
      const auto partName = nameOf(*part);
      if (partName.nameSpace != kXsd || !std::ranges::contains(known, partName.local))
        invalid(*part, "Unrecognized XML Schema restriction.");
      attributes(*part, {"value", "fixed"});
      if (!part->Attribute("value") || !trim(plainText(*part)).empty())
        invalid(*part, "An XML Schema restriction requires a value attribute.");
      if (part->Attribute("fixed"))
        markUnsupported(facet, "Fixed XML Schema restriction facets are unsupported.");
      if (partName.local.ends_with("Inclusive") || partName.local.ends_with("Exclusive")) {
        addBound(*part, partName.local, result, facet);
        continue;
      }
      if (partName.local != "enumeration") {
        markUnsupported(facet, "This XML Schema restriction facet is unsupported.");
        continue;
      }
      if (result.alternatives.size() == kMaxAlternatives)
        limit("An IDS enumeration contains too many alternatives.", part->GetLineNum());
      result.alternatives.emplace_back(attribute(*part, "value"));
    }
  } else {
    invalid(*value, "Expected an IDS simpleValue or an XML Schema restriction.");
  }
  const auto base = result.restrictionBase.value_or(expectedType);
  if (result.lower && result.upper && (base == BaseType::Integer || base == BaseType::Real) &&
      validLiteral(result.lower->value, base) && validLiteral(result.upper->value, base)) {
    // XML Schema 1.0 sections 4.3.7–10 allow equal endpoints of the
    // same kind, including the valid but empty open interval (x, x).
    const auto order = compareNumeric(result.lower->value, result.upper->value, base);
    if (order > 0 || (order == 0 && result.lower->inclusive != result.upper->inclusive))
      invalid(*value, "The lower and upper bounds contradict each other.");
  }
  for (auto& literal : result.alternatives) {
    if (base == BaseType::Real || base == BaseType::Integer)
      literal = std::string(trim(literal));
    if (base == BaseType::Real && nonFiniteLiteral(literal))
      markUnsupported(facet, "Non-finite IDS numeric comparisons are unsupported.");
    else if (!validLiteral(literal, base))
      invalid(*value, "An IDS value is invalid for its declared data type.");
  }
  return result;
}

[[nodiscard]] Cardinality facetCardinality(const XMLElement& node, bool simple) {
  const auto value = attribute(node, "cardinality", "required");
  if (value == "required") return Cardinality::Required;
  if (value == "prohibited") return Cardinality::Prohibited;
  if (value == "optional" && !simple) return Cardinality::Optional;
  invalid(node, "Invalid IDS requirement cardinality.");
}

[[nodiscard]] Facet parseFacet(const XMLElement& node, std::string_view kind,
                               bool requirement) {
  Facet facet{.kind = std::string(kind), .line = node.GetLineNum()};
  if (kind == "entity") {
    if (requirement) attributes(node, {"instructions"});
    else attributes(node, {});
    const auto children = sequence(node, {{"name", true}, {"predefinedType"}});
    facet.name = constraint(*children[0], facet, BaseType::String);
    if (!std::ranges::all_of(facet.name.alternatives, upperIfcToken))
      invalid(*children[0], "An IFC entity name must be an uppercase IFC class.");
    if (children[1]) facet.predefinedType = constraint(*children[1], facet, BaseType::String);
    return facet;
  }

  if (kind == "property") {
    if (requirement) attributes(node, {"dataType", "uri", "cardinality", "instructions"});
    else attributes(node, {"dataType"});
    const auto children = sequence(node, {{"propertySet", true}, {"baseName", true}, {"value"}});
    facet.propertySet = constraint(*children[0], facet, BaseType::String);
    facet.name = constraint(*children[1], facet, BaseType::String);
    if (node.Attribute("dataType")) {
      facet.dataType = attribute(node, "dataType");
      if (!upperIfcToken(facet.dataType))
        invalid(node, "An IDS dataType must be an uppercase IFC defined type.");
    }
    if (children[2]) {
      const auto base = ifcBaseType(facet.dataType);
      facet.value = constraint(*children[2], facet, base);
      if (!facet.dataType.empty() && base == BaseType::Other)
        markUnsupported(facet, "Value comparison for this IFC data type requires unsupported conversion.");
    }
    if (requirement) facet.cardinality = facetCardinality(node, false);
    return facet;
  }

  markUnsupported(facet, "This IDS facet is outside the supported entity and property subset.");
  if (kind == "partOf") {
    if (requirement) attributes(node, {"relation", "cardinality", "instructions"});
    else attributes(node, {"relation"});
    if (node.Attribute("relation")) {
      constexpr std::array allowed{"IFCRELAGGREGATES", "IFCRELASSIGNSTOGROUP",
          "IFCRELCONTAINEDINSPATIALSTRUCTURE", "IFCRELNESTS",
          "IFCRELVOIDSELEMENT IFCRELFILLSELEMENT"};
      if (!std::ranges::contains(allowed, attribute(node, "relation")))
        invalid(node, "Invalid IDS partOf relationship.");
    }
    if (requirement) facet.cardinality = facetCardinality(node, true);
    const auto nested = sequence(node, {{"entity", true}});
    (void)parseFacet(*nested.front(), "entity", false);
    return facet;
  }
  if (requirement) {
    if (kind == "attribute") attributes(node, {"cardinality", "instructions"});
    else attributes(node, {"uri", "cardinality", "instructions"});
    facet.cardinality = facetCardinality(node, false);
  } else {
    attributes(node, {});
  }
  const auto readAny = [&](const XMLElement* value) {
    if (value) (void)constraint(*value, facet, BaseType::Other);
  };
  if (kind == "attribute") {
    const auto children = sequence(node, {{"name", true}, {"value"}});
    readAny(children[0]);
    readAny(children[1]);
  } else if (kind == "classification") {
    const auto children = sequence(node, {{"value"}, {"system", true}});
    readAny(children[0]);
    readAny(children[1]);
  } else {
    readAny(sequence(node, {{"value"}})[0]);
  }
  return facet;
}

[[nodiscard]] std::vector<Facet> parseFacets(const XMLElement& node,
                                              bool requirement,
                                              std::stop_token stop) {
  constexpr std::array<std::string_view, 6> order{
      "entity", "partOf", "classification", "attribute", "property", "material"};
  containerContent(node);
  std::vector<Facet> facets;
  size_t previous = 0;
  for (const auto* child = node.FirstChildElement(); child; child = child->NextSiblingElement()) {
    checkModelImportCancellation(stop);
    if (facets.size() == kMaxFacets)
      limit("An IDS section contains too many facets.", child->GetLineNum());
    const auto name = nameOf(*child);
    const auto found = std::ranges::find(order, name.local);
    const auto index = static_cast<size_t>(found - order.begin());
    if (name.nameSpace != kIds || found == order.end() ||
        (!facets.empty() && (index < previous || index == 0u)))
      invalid(*child, "Unknown, duplicated, or out-of-order IDS facet.");
    try {
      facets.push_back(parseFacet(*child, name.local, requirement));
    } catch (XmlError& error) {
      error.message = (requirement ? "requirement-" : "applicability-") +
          std::to_string(facets.size() + 1) + " " + error.message;
      throw;
    }
    previous = index;
  }
  return facets;
}

struct Specification {
  std::string id;
  std::string name;
  std::vector<std::string> versions;
  Cardinality cardinality{Cardinality::Required};
  std::vector<Facet> applicability;
  std::vector<Facet> requirements;
};

void validateEntityIntersection(const Specification& spec) {
  const auto applicable = std::ranges::find(spec.applicability, "entity", &Facet::kind);
  const auto required = std::ranges::find(spec.requirements, "entity", &Facet::kind);
  if (applicable == spec.applicability.end() || required == spec.requirements.end() ||
      !applicable->unsupported.empty() || !required->unsupported.empty())
    return;

  const bool hasCommonClass = std::ranges::any_of(applicable->name.alternatives,
      [&](const std::string& name) {
        return std::ranges::contains(required->name.alternatives, name);
      });
  if (!hasCommonClass)
    throw XmlError{Outcome::InvalidIds, "disjoint-entity-classes",
        "Entity applicability and the entity requirement have no IFC class in common.",
        required->line};
}

[[nodiscard]] bool supportedVersion(std::string_view version) {
  return version == "IFC2X3" || version == "IFC4" || version == "IFC4X3_ADD2";
}

[[nodiscard]] Cardinality specificationCardinality(const XMLElement& node) {
  const auto lower = trim(attribute(node, "minOccurs", "1"));
  const auto upper = trim(attribute(node, "maxOccurs", "1"));
  if (lower == "1" && upper == "unbounded") return Cardinality::Required;
  if (lower == "0" && upper == "unbounded") return Cardinality::Optional;
  if (lower == "0" && upper == "0") return Cardinality::Prohibited;
  invalid(node, "IDS applicability requires (1, unbounded), (0, unbounded), or (0, 0).");
}

[[nodiscard]] Specification parseSpecification(const XMLElement& node,
                                                size_t index, std::stop_token stop) {
  attributes(node, {"name", "ifcVersion", "identifier", "description", "instructions"});
  const auto children = sequence(node, {{"applicability", true}, {"requirements"}});
  Specification result{.id = std::string(attribute(node, "identifier")),
                       .name = std::string(attribute(node, "name"))};
  if (trim(result.name).empty()) invalid(node, "An IDS specification needs a name.");
  if (trim(result.id).empty()) result.id = "specification-" + std::to_string(index + 1);
  auto versions = trim(attribute(node, "ifcVersion"));
  while (!versions.empty()) {
    const auto splitter = versions.find_first_of(" \r\n\t");
    const auto word = versions.substr(0, splitter);
    if (!supportedVersion(word)) invalid(node, "Invalid IDS ifcVersion value.");
    if (!std::ranges::contains(result.versions, word)) result.versions.emplace_back(word);
    versions = splitter == std::string_view::npos ? std::string_view{} : trim(versions.substr(splitter));
  }
  if (result.versions.empty()) invalid(node, "An IDS specification needs an IFC version.");
  attributes(*children[0], {"minOccurs", "maxOccurs"});
  result.cardinality = specificationCardinality(*children[0]);
  try {
    result.applicability = parseFacets(*children[0], false, stop);
    if (children[1]) {
      if (result.cardinality == Cardinality::Prohibited)
        invalid(*children[1], "A prohibited IDS specification cannot contain a requirements section.");
      attributes(*children[1], {"description"});
      result.requirements = parseFacets(*children[1], true, stop);
    }
  } catch (XmlError& error) {
    error.message = result.id + "/" + error.message;
    throw;
  }
  validateEntityIntersection(result);
  return result;
}

[[nodiscard]] std::vector<Specification> parse(std::string_view xml, std::stop_token stop) {
  if (xml.size() > kMaxIdsXmlBytes) limit("The IDS document exceeds the 4 MiB size limit.");
  if (!validXmlCharacters(xml, stop) || !validXmlReferences(xml, stop))
    throw XmlError{Outcome::InvalidIds, "invalid-xml", "Invalid XML characters or entity reference.", 0};
  tinyxml2::XMLDocument document(true, tinyxml2::PRESERVE_WHITESPACE);
  if (document.Parse(xml.data(), xml.size()) != tinyxml2::XML_SUCCESS) {
    throw XmlError{Outcome::InvalidIds, "invalid-xml",
                   document.ErrorStr() ? document.ErrorStr() : "Invalid XML document.",
                   document.ErrorLineNum()};
  }
  checkModelImportCancellation(stop);
  const auto* root = document.RootElement();
  if (!root) throw XmlError{Outcome::InvalidIds, "invalid-xml", "The IDS document has no root.", 0};
  for (const auto* child = document.FirstChild(); child; child = child->NextSibling()) {
    if (child == root || child->ToComment()) continue;
    if (const auto* declaration = child->ToDeclaration();
        declaration && std::string_view(declaration->Value()).starts_with("xml ")) continue;
    throw XmlError{Outcome::InvalidIds, "invalid-xml",
        "Unexpected top-level XML content or document type declaration.", child->GetLineNum()};
  }
  const auto name = nameOf(*root);
  if (name.nameSpace != kIds || name.local != "ids")
    invalid(*root, "Expected an IDS root in the buildingSMART IDS namespace.");
  attributes(*root, {});
  const auto sections = sequence(*root, {{"info", true}, {"specifications", true}});
  attributes(*sections[0], {});
  for (const auto* entry : sequence(*sections[0], {{"title", true}, {"copyright"},
           {"version"}, {"description"}, {"author"}, {"date"}, {"purpose"}, {"milestone"}})) {
    if (!entry) continue;
    attributes(*entry, {});
    (void)plainText(*entry);
  }
  attributes(*sections[1], {});
  containerContent(*sections[1]);
  std::vector<Specification> specifications;
  for (const auto* node = sections[1]->FirstChildElement(); node; node = node->NextSiblingElement()) {
    checkModelImportCancellation(stop);
    if (specifications.size() == kMaxSpecifications)
      limit("The IDS document contains too many specifications.", node->GetLineNum());
    const auto nodeName = nameOf(*node);
    if (nodeName.nameSpace != kIds || nodeName.local != "specification")
      invalid(*node, "Expected an IDS specification.");
    specifications.push_back(parseSpecification(*node, specifications.size(), stop));
  }
  if (specifications.empty()) invalid(*sections[1], "The IDS document contains no specifications.");
  return specifications;
}

struct Check {
  Outcome outcome;
  std::string_view reason;
  std::string_view message;
  std::string observed;
  std::optional<NumericEvidence> numeric;
};

struct Work {
  std::stop_token stop;
  size_t checks{};
  size_t findings{};
  size_t evidenceBytes{};

  void count() {
    if ((checks & 255u) == 0u) checkModelImportCancellation(stop);
    if (checks == kMaxChecks) limit("The IDS evaluation reached its work limit.");
    ++checks;
  }

  void add(SpecificationResult& specification, Finding finding) {
    size_t added = finding.facet.size() + finding.reason.size() + finding.message.size() +
        finding.guid.size() + finding.sourceId.size() + finding.elementName.size() +
        finding.expected.size() + finding.observed.size();
    if (const auto& evidence = finding.numeric) {
      const auto& units = evidence->measure;
      added += evidence->rawValue.size() + evidence->dataType.size() + units.rawUnit.size() +
          units.unitSource.size() + units.canonicalUnit.size() + units.diagnostic.size() +
          (evidence->lower ? evidence->lower->value.size() : 0) +
          (evidence->upper ? evidence->upper->value.size() : 0);
    }
    if (findings == kMaxFindings || added > kMaxEvidenceBytes - evidenceBytes)
      limit("The IDS report reached its evidence limit. Results are incomplete.");
    ++findings;
    evidenceBytes += added;
    specification.outcome = std::max(specification.outcome, finding.outcome);
    specification.findings.push_back(std::move(finding));
  }
};

[[nodiscard]] bool matches(const Constraint& constraint, std::string_view observed,
                           BaseType base, Work& work) {
  for (const auto& expected : constraint.alternatives) {
    work.count();
    switch (base) {
    case BaseType::String:
      if (expected == observed) return true;
      break;
    case BaseType::Boolean: {
      const auto actual = readBoolean(observed, true);
      const auto wanted = readBoolean(expected, false);
      if (actual && wanted && *actual == *wanted) return true;
      break;
    }
    case BaseType::Integer: {
      const auto actual = readInteger(observed);
      const auto wanted = readInteger(expected);
      if (actual && wanted && *actual == *wanted) return true;
      break;
    }
    case BaseType::Real: {
      if (readReal(observed) && readReal(expected) &&
          compareNumeric(observed, expected, base, -1) >= 0 &&
          compareNumeric(observed, expected, base, 1) <= 0)
        return true;
      break;
    }
    case BaseType::Other: return false;
    }
  }
  return false;
}

[[nodiscard]] std::string expectedEvidence(const Facet& facet) {
  if (facet.kind == "entity") {
    std::string result = facet.name.describe();
    if (facet.predefinedType) result += " with predefined type " + facet.predefinedType->describe();
    return result;
  }
  if (facet.kind != "property") return {};
  std::string result = facet.propertySet->describe() + " / " + facet.name.describe();
  if (!facet.dataType.empty()) result += " of type " + facet.dataType;
  if (facet.value) result += " with value " + facet.value->describe();
  if (facet.cardinality == Cardinality::Prohibited) result = "Prohibited " + result;
  return result;
}

[[nodiscard]] Check checkEntity(const Facet& facet, const ModelElement& model,
                                 Work& work) {
  if (!matches(facet.name, model.entity, BaseType::String, work))
    return {Outcome::Fail, "entity-mismatch", "The IFC entity does not match.", model.entity};
  if (facet.predefinedType) {
    if (!model.predefinedTypeComplete)
      return {Outcome::Unsupported, "predefined-type-unavailable",
              "The IFC predefined type could not be verified.", model.predefinedType};
    if (model.predefinedType.empty())
      return {Outcome::Fail, "predefined-type-missing",
              "The IFC entity has no predefined type.", {}};
    if (!matches(*facet.predefinedType, model.predefinedType, BaseType::String, work) &&
        !(model.predefinedUserDefined &&
          matches(*facet.predefinedType, "USERDEFINED", BaseType::String, work)))
      return {Outcome::Fail, "predefined-type-mismatch",
              "The IFC predefined type does not match.", model.predefinedType};
  }
  std::string observed = model.entity;
  if (facet.predefinedType) observed += " / " + model.predefinedType;
  return {Outcome::Pass, "entity-matches", "The IFC entity matches.", std::move(observed)};
}

[[nodiscard]] Check checkPropertyValue(const Facet& facet, const ModelProperty& property,
                                        NumericEvidence* numeric, Work& work) {
  constexpr auto unsupported = Outcome::Unsupported;
  if (property.presence == PropertyPresence::Unsupported)
    return {unsupported, "property-evidence-unavailable",
            "This IFC property value cannot be verified.", property.value};
  if (property.presence == PropertyPresence::Empty || property.value.empty() ||
      (property.dataType == "IFCLOGICAL" &&
       (property.value == "U" || property.value == ".U." || property.value == "unknown")))
    return {Outcome::Fail, "property-empty", "The IFC property has no usable value.", {}};
  if (!facet.dataType.empty() && facet.dataType != property.dataType)
    return {Outcome::Fail, "property-type-mismatch",
            "The IFC property has a different data type.", property.dataType};
  if (facet.value) {
    const auto base = ifcBaseType(property.dataType);
    if (base == BaseType::Other)
      return {unsupported, "property-value-type-unsupported",
              "Value comparison for this IFC data type is unsupported.", property.value};
    if (facet.value->restrictionBase && *facet.value->restrictionBase != base)
      return {Outcome::Fail, "property-type-mismatch",
              "The IFC property is incompatible with the IDS restriction base type.", property.dataType};
    std::string_view actual = property.value;
    std::string converted;
    if (numeric) {
      if (actual.size() > kMaxTextBytes || !validLiteral(actual, base) ||
          (property.dataType == "IFCPOSITIVEINTEGER" && compareInteger(actual, "0") <= 0))
        return {unsupported, "property-numeric-invalid",
                "The numeric IFC value cannot be verified.", property.value};
      auto& units = numeric->measure;
      if (geometricMeasure(property.dataType)) {
        if (!units.factor || !std::isfinite(*units.factor) || *units.factor <= 0 ||
            !units.canonicalValue || !std::isfinite(*units.canonicalValue) || !units.diagnostic.empty())
          return {unsupported, "property-unit-unsupported",
                  "The IFC value cannot be converted to the required SI unit.", property.value};
        if (*units.factor != 1.) {
          converted = convertedDecimal(actual, *units.factor);
          actual = converted;
        }
        units.canonicalValue = readReal(actual);
        if (!units.canonicalValue)
          return {unsupported, "property-numeric-invalid", "The converted number is out of range.", property.value};
      }
      const auto outside = [&](const NumericBound& bound, int direction) {
        work.count();
        const int edge = bound.inclusive ? -direction : direction;
        const int order = compareNumeric(actual, bound.value, base, edge);
        if (order == 0) return base == BaseType::Integer && !bound.inclusive;
        return direction > 0 ? order < 0 : order > 0;
      };
      if (numeric->lower && outside(*numeric->lower, 1))
        return {Outcome::Fail, "property-below-minimum",
                "The IFC property does not satisfy the lower bound.", property.value};
      if (numeric->upper && outside(*numeric->upper, -1))
        return {Outcome::Fail, "property-above-maximum",
                "The IFC property does not satisfy the upper bound.", property.value};
    }
    if (!facet.value->alternatives.empty() && !matches(*facet.value, actual, base, work))
      return {Outcome::Fail, "property-value-mismatch",
              "The IFC property has a different value.", property.value};
  }
  return {Outcome::Pass, "property-matches", "The IFC property satisfies the requirement.", property.value};
}

[[nodiscard]] Check checkProperty(const Facet& facet, const ModelElement& model,
                                   Work& work) {
  if (!model.propertiesComplete)
    return {Outcome::Unsupported, "property-evidence-unavailable",
            "The IFC product has incomplete property evidence.", {}};

  std::optional<Check> failure, unsupported, satisfied;
  for (const auto& property : model.properties) {
    work.count();
    if (!matches(*facet.propertySet, property.propertySet, BaseType::String, work) ||
        !matches(facet.name, property.name, BaseType::String, work))
      continue;
    std::optional<NumericEvidence> numeric;
    const auto type = ifcBaseType(property.dataType);
    if (facet.value && (type == BaseType::Integer || type == BaseType::Real)) {
      auto& evidence = numeric.emplace();
      evidence.rawValue = property.value;
      evidence.dataType = property.dataType;
      evidence.lower = facet.value->lower;
      evidence.upper = facet.value->upper;
      if (geometricMeasure(property.dataType)) {
        if (property.measure)
          evidence.measure = *property.measure;
        else
          evidence.measure.diagnostic = "No IFC measure unit evidence";
      } else if (property.presence == PropertyPresence::Value &&
                 validLiteral(property.value, type) &&
                 (property.dataType != "IFCPOSITIVEINTEGER" || compareInteger(property.value, "0") > 0)) {
        evidence.measure.factor = 1.;
        evidence.measure.canonicalValue = readReal(property.value);
      } else {
        evidence.measure.diagnostic = "Invalid or missing numeric IFC value";
      }
    }
    auto result = checkPropertyValue(facet, property, numeric ? &*numeric : nullptr, work);
    result.numeric = std::move(numeric);
    if (result.outcome == Outcome::Unsupported) {
      if (!unsupported) unsupported = std::move(result);
    } else if (result.outcome == Outcome::Fail) {
      if (!failure) failure = std::move(result);
    } else if (facet.cardinality == Cardinality::Prohibited) {
      return {Outcome::Fail, "prohibited-property", "An IFC property matches the prohibition.",
              std::move(result.observed), std::move(result.numeric)};
    } else if (!satisfied) {
      satisfied = std::move(result);
    }
  }
  if (unsupported) return std::move(*unsupported);
  if (facet.cardinality == Cardinality::Prohibited)
    return {Outcome::Pass, "no-prohibited-property", "No IFC property matches the prohibition.",
            failure ? std::move(failure->observed) : std::string{},
            failure ? std::move(failure->numeric) : std::nullopt};
  // A pinned IDS 1.0 optional property does not cause failure. Preserve its
  // observed mismatch so the reviewer can still inspect the recommendation.
  if (facet.cardinality == Cardinality::Optional && (failure || !satisfied))
    return {Outcome::Pass, "optional-property-not-satisfied",
            failure ? failure->message : "The optional IFC property is absent.",
            failure ? std::move(failure->observed) : std::string{},
            failure ? std::move(failure->numeric) : std::nullopt};
  if (failure) return std::move(*failure);
  if (satisfied) return std::move(*satisfied);
  return {Outcome::Fail, "property-missing", "The IFC property is absent.", {}};
}

[[nodiscard]] Check checkFacet(const Facet& facet, const ModelElement& model, Work& work) {
  return facet.kind == "entity" ? checkEntity(facet, model, work)
                               : checkProperty(facet, model, work);
}

[[nodiscard]] Finding finding(std::string kind, std::optional<size_t> index,
                               Check check, std::string expected = {},
                               const ModelElement* model = nullptr) {
  return {
      .requirementIndex = index,
      .outcome = check.outcome,
      .facet = std::move(kind),
      .reason = std::string(check.reason),
      .message = std::string(check.message),
      .guid = model ? model->guid : std::string{},
      .sourceId = model ? model->sourceId : std::string{},
      .elementName = model ? model->name : std::string{},
      .expected = std::move(expected),
      .observed = std::move(check.observed),
      .numeric = std::move(check.numeric),
  };
}

[[nodiscard]] bool coverageAllows(
    const Specification& spec, const std::unordered_set<std::string_view>& covered) {
  if (covered.empty()) return true;
  const auto entity = std::ranges::find(spec.applicability, "entity", &Facet::kind);
  return entity != spec.applicability.end() &&
      std::ranges::all_of(entity->name.alternatives,
          [&](std::string_view name) { return covered.contains(name); });
}

void evaluateSpecification(const Specification& spec, std::string_view modelVersion,
                           std::span<const ModelElement> elements,
                           const std::unordered_set<std::string_view>& covered,
                           SpecificationResult& result, Work& work) {
  bool canSelect = true;
  for (const auto& facet : spec.applicability) {
    if (facet.unsupported.empty()) continue;
    work.add(result, finding(facet.kind, {}, {Outcome::Unsupported, "unsupported-applicability",
        facet.unsupported, {}}));
    canSelect = false;
  }
  for (size_t index = 0; index < spec.requirements.size(); ++index) {
    const auto& facet = spec.requirements[index];
    if (!facet.unsupported.empty())
      work.add(result, finding(facet.kind, index, {Outcome::Unsupported, "unsupported-requirement",
          facet.unsupported, {}}));
  }
  if (!std::ranges::contains(spec.versions, modelVersion)) {
    std::string expected;
    for (const auto& version : spec.versions) {
      if (!expected.empty()) expected += ' ';
      expected += version;
    }
    work.add(result, finding("specification", {}, {Outcome::Unsupported, "ifc-version-not-targeted",
        "The specification does not target this IFC version.", std::string(modelVersion)},
        std::move(expected)));
    return;
  }
  if (!canSelect) return;
  if (!coverageAllows(spec, covered)) {
    work.add(result, finding("specification", {}, {Outcome::Unsupported, "entity-scope-unsupported",
        "The IFC entity coverage is insufficient for this applicability.", {}}));
    return;
  }

  bool unknownApplicability = false;
  for (const auto& element : elements) {
    work.count();
    const Facet* unknownFacet = nullptr;
    std::optional<Check> unknown;
    bool applies = true;
    for (const auto& facet : spec.applicability) {
      auto check = checkFacet(facet, element, work);
      if (check.outcome == Outcome::Fail) {
        applies = false;
        break;
      }
      if (check.outcome == Outcome::Unsupported && !unknown) {
        unknownFacet = &facet;
        unknown = std::move(check);
      }
    }
    if (!applies) continue;
    if (unknown) {
      unknownApplicability = true;
      work.add(result, finding(unknownFacet->kind, {}, std::move(*unknown),
          expectedEvidence(*unknownFacet), &element));
      continue;
    }
    ++result.applicableCount;
    if (spec.cardinality == Cardinality::Prohibited) {
      work.add(result, finding("specification", {}, {Outcome::Fail, "prohibited-element",
          "An IFC element matches prohibited applicability.", element.entity},
          "No applicable elements", &element));
      continue;
    }
    for (size_t index = 0; index < spec.requirements.size(); ++index) {
      work.count();
      const auto& facet = spec.requirements[index];
      if (!facet.unsupported.empty()) continue;
      work.add(result, finding(facet.kind, index, checkFacet(facet, element, work),
          expectedEvidence(facet), &element));
    }
  }
  if (result.applicableCount != 0u) {
    if (spec.requirements.empty() && spec.cardinality != Cardinality::Prohibited)
      work.add(result, finding("specification", {}, {Outcome::Pass, "applicability-satisfied",
          "The IFC model meets the applicability cardinality.", std::to_string(result.applicableCount)}));
    return;
  }
  if (unknownApplicability) return;
  if (spec.cardinality == Cardinality::Required) {
    work.add(result, finding("specification", {}, {Outcome::Fail, "no-applicable-elements",
        "The required specification has no applicable IFC elements.", "0"}, "At least one applicable element"));
  } else if (spec.cardinality == Cardinality::Optional) {
    work.add(result, finding("specification", {}, {Outcome::Pass, "no-applicable-elements",
        "No IFC elements match the optional specification.", "0"}));
  } else {
    work.add(result, finding("specification", {}, {Outcome::Pass, "no-prohibited-elements",
        "No IFC elements match prohibited applicability.", "0"}));
  }
}

void validateModel(const ModelSource& model, Work& work) {
  if (!model.complete)
    throw XmlError{Outcome::Unsupported, "model-evidence-incomplete",
                   "IFC entity evidence is incomplete.", 0};
  if (!supportedVersion(model.ifcVersion))
    throw XmlError{Outcome::Unsupported, "model-ifc-version-unsupported",
                   "The IFC source version is unavailable or unsupported.", 0};
  if (model.elements.size() > kMaxIdsModelElements)
    limit("The IFC source exceeds the IDS element limit.");
  size_t properties = 0;
  for (const auto& element : model.elements) {
    work.count();
    if (element.properties.size() > kMaxIdsModelProperties - properties)
      limit("The IFC source exceeds the IDS property limit.");
    properties += element.properties.size();
  }
}

} // namespace

Report Validate(std::string_view idsXml, const ModelSource& model, std::stop_token stop) {
  checkModelImportCancellation(stop);
  Report report;
  try {
    const auto specifications = parse(idsXml, stop);
    Work work{.stop = stop};
    validateModel(model, work);
    const std::unordered_set<std::string_view> covered(model.supportedEntities.begin(),
                                                       model.supportedEntities.end());
    for (const auto& specification : specifications) {
      checkModelImportCancellation(stop);
      const size_t index = report.specifications.size();
      auto& current = report.specifications.emplace_back(SpecificationResult{
          .index = index, .id = specification.id, .name = specification.name});
      // If a work limit is reached, preserve partial evidence and mark this
      // specification and the overall report as unsupported.
      try {
        evaluateSpecification(specification, model.ifcVersion, model.elements,
                              covered, current, work);
      } catch (const XmlError& error) {
        current.outcome = std::max(current.outcome, error.outcome);
        throw;
      }
      report.outcome = std::max(report.outcome, current.outcome);
    }
  } catch (const XmlError& error) {
    report.outcome = std::max(report.outcome, error.outcome);
    report.diagnostics.push_back({error.outcome, error.reason, error.message, error.line});
  }
  checkModelImportCancellation(stop);
  return report;
}

} // namespace container::util::ids
