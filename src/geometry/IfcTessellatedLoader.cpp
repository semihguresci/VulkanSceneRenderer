#include "Container/geometry/IfcTessellatedLoader.h"

#include "BimImportInput.h"
#include "BimServiceRoutes.h"
#include "Container/geometry/CoordinateSystem.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/geometry/PolylineGeometry.h"
#include "Container/geometry/SweptDiskGeometry.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SiteReferenceLabel.h"
#include "IfcAreaProfileGeometry.h"
#include "IfcBooleanDisplay.h"
#include "IfcBrepFaceGeometry.h"
#include "IfcBrepPcurveLift.h"
#include "IfcBrepTrimPlacement.h"
#include "IfcCurveReader.h"
#include "IfcCurveStroke.h"
#include "IfcStructuralAreaShapes.h"
#include "IfcSweptSurfaceMesh.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <compare>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <manifold/manifold.h>
#include <manifold/polygon.h>
#include <mapbox/earcut.hpp>

namespace container::geometry::ifc {
namespace {

using detail::Entity;
using detail::StepValue;

constexpr size_t kMaxSemanticStepValues = 4'000'000;
constexpr size_t kMaxSemanticStepEntities = 1'000'000;

struct MeshGroup {
  uint32_t meshId{0};
  glm::vec4 color{0.8f, 0.82f, 0.86f, 1.0f};
  dotbim::GeometryKind geometryKind{dotbim::GeometryKind::Mesh};
  bool hasAuthoredCurveWidth{};
  bool surfaceOnly{};
  glm::vec3 localOrigin{0.f};
};

struct BoxSolid {
  glm::vec3 minBounds{0.0f};
  glm::vec3 maxBounds{0.0f};
  glm::vec4 color{0.8f, 0.82f, 0.86f, 1.0f};
};

struct GeometryInstance {
  uint32_t geometryId{0};
  glm::mat4 transform{1.0f};
  std::optional<glm::vec4> curveColor{};
  // Sectioned surfaces and their pcurves can vary with the product's guides.
  const MeshGroup *contextualGroup{};
  bool authoredServiceAxis{};
  bool draftingCurve{};
};

struct CurveStrokeStyles {
  uint32_t width{};
  uint32_t pattern{};

  auto operator<=>(const CurveStrokeStyles &) const = default;
};

struct CurveStyleReference {
  uint32_t styleId{};
  std::optional<glm::vec4> color;
};

struct ItemCurveStyle {
  CurveStyleReference explicitStyle;
  uint32_t legacyStroke{};
};

struct CurvePresentation {
  std::optional<glm::vec4> color;
  std::optional<glm::vec4> directColor;
  const CurveStyleReference *layer{};
  CurveStrokeStyles stroke;
  bool authoredServiceAxis{};
};

struct StoreyMetadata {
  std::string id{};
  std::string name{};
};

struct SemanticMaterialMetadata {
  std::string name{};
  std::string category{};

  [[nodiscard]] bool empty() const noexcept {
    return name.empty() && category.empty();
  }
};

struct ProductMetadata {
  std::string guid{};
  std::string displayName{};
  std::string objectType{};
  std::string storeyName{};
  std::string storeyId{};
  std::string materialName{};
  std::string materialCategory{};
  std::string discipline{};
  std::string phase{};
  std::string fireRating{};
  std::string loadBearing{};
  std::string status{};
  std::string sourceId{};
  std::vector<container::geometry::dotbim::ElementProperty> properties{};
  dotbim::ServiceRouteDiscipline serviceRouteDiscipline{};
};

struct LengthUnitMetadata {
  bool authored{false};
  double metersPerUnit{1.0};
  std::string sourceUnits{};
};

std::string upperAscii(std::string value) {
  std::ranges::transform(value, value.begin(), [](unsigned char c) {
    return static_cast<char>(std::toupper(c));
  });
  return value;
}

std::string semanticPropertyKey(std::string_view value) {
  std::string key;
  key.reserve(value.size());
  for (char c : value) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
      key.push_back(
          static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
  }
  return key;
}

float sanitizeImportScale(float scale) {
  if (!std::isfinite(scale) || scale <= 0.0f) {
    return 1.0f;
  }
  return std::clamp(scale, 0.001f, 1000.0f);
}

std::string ifcSiLengthUnitLabel(const std::optional<std::string> &prefix) {
  if (!prefix.has_value()) {
    return "metre";
  }
  if (*prefix == "MILLI") {
    return "millimetre";
  }
  if (*prefix == "CENTI") {
    return "centimetre";
  }
  if (*prefix == "DECI") {
    return "decimetre";
  }
  if (*prefix == "KILO") {
    return "kilometre";
  }
  return "metre";
}

container::geometry::dotbim::ModelUnitMetadata
makeUnitMetadata(const LengthUnitMetadata &lengthUnit, float importScale) {
  const float sanitizedImportScale = sanitizeImportScale(importScale);
  container::geometry::dotbim::ModelUnitMetadata metadata{};
  if (lengthUnit.authored) {
    metadata.hasSourceUnits = true;
    metadata.sourceUnits = lengthUnit.sourceUnits;
    metadata.hasMetersPerUnit = true;
    metadata.metersPerUnit = static_cast<float>(lengthUnit.metersPerUnit);
  }
  metadata.hasImportScale = true;
  metadata.importScale = sanitizedImportScale;
  metadata.hasEffectiveImportScale = true;
  metadata.effectiveImportScale =
      sanitizedImportScale *
      (lengthUnit.authored ? metadata.metersPerUnit : 1.0f);
  return metadata;
}

class ValueParser {
public:
  ValueParser(std::string_view text, std::stop_token stop, size_t *semanticValueCount = nullptr)
      : text_(text), stop_(stop), semanticValueCount_(semanticValueCount) {}

  StepValue parseArguments() {
    StepValue result{};
    result.kind = StepValue::Kind::List;

    while (true) {
      skipWhitespace();
      if (atEnd()) {
        break;
      }

      result.list.push_back(parseValue());
      skipWhitespace();
      if (atEnd()) {
        break;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        if (semanticValueCount_) {
          skipWhitespace();
          if (atEnd())
            throw std::runtime_error("trailing IFC argument separator");
        }
        continue;
      }
      throw std::runtime_error("unexpected IFC argument token near offset " +
                               std::to_string(pos_));
    }

    return result;
  }

private:
  [[nodiscard]] bool atEnd() const { return pos_ >= text_.size(); }

  void checkpoint() {
    if (pos_ >= nextCheckpoint_) {
      container::util::checkModelImportCancellation(stop_);
      nextCheckpoint_ = pos_ + 4096u;
    }
  }

  void skipWhitespace() {
    while (!atEnd() &&
           std::isspace(static_cast<unsigned char>(text_[pos_])) != 0) {
      checkpoint();
      ++pos_;
    }
  }

  StepValue parseValue() {
    if (semanticValueCount_ && ++*semanticValueCount_ > kMaxSemanticStepValues)
      throw std::runtime_error("IFC metadata exceeds the supported value count");
    checkpoint();
    skipWhitespace();
    if (atEnd()) {
      return {};
    }

    const char c = text_[pos_];
    if (c == '(') {
      return parseList();
    }
    if (c == '\'') {
      return parseString();
    }
    if (c == '#') {
      return parseRef();
    }
    if (c == '.') {
      return parseEnum();
    }
    if (c == '$' || c == '*') {
      ++pos_;
      // Semantic readers must distinguish a derived attribute (*) from
      // an unset optional unit ($), which can inherit a project default.
      StepValue value{};
      if (semanticValueCount_ && c == '*') value.text = "*";
      return value;
    }
    return parseTokenOrTypedValue();
  }

  StepValue parseList() {
    StepValue result{};
    result.kind = StepValue::Kind::List;
    ++pos_;

    while (true) {
      skipWhitespace();
      if (atEnd()) {
        throw std::runtime_error("unterminated IFC list value");
      }
      if (text_[pos_] == ')') {
        ++pos_;
        break;
      }

      result.list.push_back(parseValue());
      skipWhitespace();
      if (atEnd()) {
        throw std::runtime_error("unterminated IFC list value");
      }
      if (text_[pos_] == ',') {
        ++pos_;
        if (semanticValueCount_) {
          skipWhitespace();
          if (atEnd() || text_[pos_] == ')')
            throw std::runtime_error("trailing IFC list separator");
        }
        continue;
      }
      if (text_[pos_] == ')') {
        ++pos_;
        break;
      }
      throw std::runtime_error("unexpected IFC list token near offset " +
                               std::to_string(pos_));
    }

    return result;
  }

  StepValue parseString() {
    StepValue result{};
    result.kind = StepValue::Kind::String;
    ++pos_;

    while (!atEnd()) {
      checkpoint();
      const char c = text_[pos_++];
      if (c == '\'') {
        if (!atEnd() && text_[pos_] == '\'') {
          result.text.push_back('\'');
          ++pos_;
          continue;
        }
        return result;
      }
      result.text.push_back(c);
    }

    throw std::runtime_error("unterminated IFC string value");
  }

  StepValue parseRef() {
    StepValue result{};
    result.kind = StepValue::Kind::Ref;
    ++pos_;
    const size_t start = pos_;
    while (!atEnd() &&
           std::isdigit(static_cast<unsigned char>(text_[pos_])) != 0) {
      checkpoint();
      ++pos_;
    }
    if (start == pos_) {
      throw std::runtime_error("IFC reference is missing an id");
    }
    const std::string digits(text_.substr(start, pos_ - start));
    const auto parsed = std::stoull(digits);
    if (parsed > std::numeric_limits<uint32_t>::max()) {
      throw std::runtime_error("IFC reference id exceeds uint32 range");
    }
    result.ref = static_cast<uint32_t>(parsed);
    return result;
  }

  StepValue parseEnum() {
    StepValue result{};
    result.kind = StepValue::Kind::Enum;
    ++pos_;
    const size_t start = pos_;
    while (!atEnd() && text_[pos_] != '.') {
      checkpoint();
      ++pos_;
    }
    if (atEnd()) {
      throw std::runtime_error("unterminated IFC enum value");
    }
    result.text = upperAscii(std::string(text_.substr(start, pos_ - start)));
    ++pos_;
    return result;
  }

  StepValue parseTokenOrTypedValue() {
    const size_t start = pos_;
    while (!atEnd()) {
      checkpoint();
      const char c = text_[pos_];
      if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == ',' ||
          c == '(' || c == ')') {
        break;
      }
      ++pos_;
    }

    if (start == pos_) {
      throw std::runtime_error("unexpected IFC value token near offset " +
                               std::to_string(pos_));
    }

    const std::string token(text_.substr(start, pos_ - start));
    skipWhitespace();
    if (!atEnd() && text_[pos_] == '(') {
      auto result = parseList();
      result.text = upperAscii(token);
      return result;
    }

    char *end = nullptr;
    const double number = std::strtod(token.c_str(), &end);
    if (end != token.c_str() && end != nullptr && *end == '\0' &&
        std::isfinite(number)) {
      StepValue result{};
      result.kind = StepValue::Kind::Number;
      result.number = number;
      if (semanticValueCount_)
        result.text = token;
      return result;
    }

    StepValue result{};
    result.kind = StepValue::Kind::Text;
    result.text = upperAscii(token);
    return result;
  }

  std::string_view text_{};
  size_t pos_{0};
  std::stop_token stop_;
  size_t nextCheckpoint_{0};
  size_t *semanticValueCount_{};
};

bool isIdentChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

enum class ProfileSchema { Unspecified, Ifc2x3, Ifc4 };

// Read FILE_SCHEMA only from top-level header statements. A model name,
// description or STEP comment may contain the same text.
ProfileSchema profileSchema(std::string_view step, std::stop_token stop) {
  step = step.substr(0, std::min<size_t>(step.size(), 1u << 20));
  bool inHeader = false;
  size_t statement = 0;
  size_t nextCancellationCheck = 0;
  bool literal = false;
  for (size_t pos = 0; pos < step.size(); ++pos) {
    if (pos >= nextCancellationCheck) {
      container::util::checkModelImportCancellation(stop);
      nextCancellationCheck = pos + 4096;
    }
    const char c = step[pos];
    if (c == '\'') {
      if (literal && pos + 1 < step.size() && step[pos + 1] == '\'')
        ++pos;
      else
        literal = !literal;
      continue;
    }
    if (literal)
      continue;
    if (step.substr(pos, 2) == "/*") {
      const auto end = step.find("*/", pos + 2);
      if (end == std::string_view::npos)
        break;
      if (statement == pos)
        statement = end + 2;
      pos = end + 1;
      continue;
    }
    if (pos == statement && std::isspace(static_cast<unsigned char>(c))) {
      ++statement;
      continue;
    }
    if (c == '#' && !inHeader)
      break;
    if (c != ';')
      continue;
    auto row = step.substr(statement, pos - statement);
    statement = pos + 1;
    const auto keywordEnd = row.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789");
    const auto keyword = upperAscii(std::string(row.substr(0, keywordEnd)));
    if (keyword == "HEADER")
      inHeader = true;
    if (!inHeader)
      continue;
    if (keyword == "ENDSEC")
      break;
    if (keyword != "FILE_SCHEMA")
      continue;
    row.remove_prefix(keyword.size());
    const auto skipTrivia = [&] {
      while (!row.empty()) {
        if (std::isspace(static_cast<unsigned char>(row.front()))) {
          row.remove_prefix(1);
        } else if (row.starts_with("/*")) {
          const auto end = row.find("*/", 2);
          row.remove_prefix(end == std::string_view::npos ? row.size() : end + 2);
        } else {
          break;
        }
      }
    };
    const auto take = [&](char delimiter) {
      skipTrivia();
      if (row.empty() || row.front() != delimiter)
        return false;
      row.remove_prefix(1);
      return true;
    };
    if (!take('(') || !take('(') || !take('\''))
      break;
    const auto quote = row.find('\'');
    if (quote == std::string_view::npos || quote > 64)
      break;
    const auto schema = upperAscii(std::string(row.substr(0, quote)));
    row.remove_prefix(quote + 1);
    if (!take(')') || !take(')'))
      break;
    skipTrivia();
    if (!row.empty())
      break;
    if (schema == "IFC2X3" || schema.starts_with("IFC2X3_"))
      return ProfileSchema::Ifc2x3;
    if (schema == "IFC4" || schema.starts_with("IFC4_") || schema.starts_with("IFC4X"))
      return ProfileSchema::Ifc4;
    break;
  }
  return ProfileSchema::Unspecified;
}

size_t findMatchingParen(std::string_view text, size_t openPos, std::stop_token stop) {
  size_t depth = 0;
  bool inString = false;
  for (size_t i = openPos; i < text.size(); ++i) {
    if ((i % 4096u) == 0u)
      container::util::checkModelImportCancellation(stop);
    const char c = text[i];
    if (inString) {
      if (c == '\'') {
        if (i + 1u < text.size() && text[i + 1u] == '\'') {
          ++i;
        } else {
          inString = false;
        }
      }
      continue;
    }

    if (c == '\'') {
      inString = true;
      continue;
    }
    if (c == '(') {
      // Argument parsing and StepValue destruction both recurse through lists.
      if (depth == 128)
        throw std::runtime_error("IFC entity exceeds the argument nesting limit");
      ++depth;
      continue;
    }
    if (c == ')') {
      if (depth == 0u) {
        throw std::runtime_error("IFC parser encountered unmatched ')'");
      }
      --depth;
      if (depth == 0u) {
        return i;
      }
    }
  }
  throw std::runtime_error("IFC entity has unterminated argument list");
}

std::unordered_map<uint32_t, Entity> parseEntities(std::string_view text,
                                                  std::stop_token stop) {
  std::unordered_map<uint32_t, Entity> entities;

  size_t pos = 0;
  while (pos < text.size()) {
    container::util::checkModelImportCancellation(stop);
    const size_t hash = text.find('#', pos);
    if (hash == std::string_view::npos) {
      break;
    }

    size_t cursor = hash + 1u;
    if (cursor >= text.size() ||
        std::isdigit(static_cast<unsigned char>(text[cursor])) == 0) {
      pos = cursor;
      continue;
    }

    const size_t idStart = cursor;
    while (cursor < text.size() &&
           std::isdigit(static_cast<unsigned char>(text[cursor])) != 0) {
      ++cursor;
    }
    const size_t idEnd = cursor;

    while (cursor < text.size() &&
           std::isspace(static_cast<unsigned char>(text[cursor])) != 0) {
      ++cursor;
    }
    if (cursor >= text.size() || text[cursor] != '=') {
      pos = cursor;
      continue;
    }
    ++cursor;
    while (cursor < text.size() &&
           std::isspace(static_cast<unsigned char>(text[cursor])) != 0) {
      ++cursor;
    }

    const size_t typeStart = cursor;
    while (cursor < text.size() && isIdentChar(text[cursor])) {
      ++cursor;
    }
    if (typeStart == cursor) {
      pos = cursor;
      continue;
    }

    const std::string type =
        upperAscii(std::string(text.substr(typeStart, cursor - typeStart)));
    while (cursor < text.size() &&
           std::isspace(static_cast<unsigned char>(text[cursor])) != 0) {
      ++cursor;
    }
    if (cursor >= text.size() || text[cursor] != '(') {
      pos = cursor;
      continue;
    }

    const size_t close = findMatchingParen(text, cursor, stop);
    const std::string digits(text.substr(idStart, idEnd - idStart));
    const auto parsedId = std::stoull(digits);
    if (parsedId > std::numeric_limits<uint32_t>::max()) {
      throw std::runtime_error("IFC entity id exceeds uint32 range");
    }

    const std::string_view argsText =
        text.substr(cursor + 1u, close - cursor - 1u);
    Entity entity{};
    entity.id = static_cast<uint32_t>(parsedId);
    entity.type = type;
    entity.args = ValueParser(argsText, stop).parseArguments();
    entities[entity.id] = std::move(entity);
    pos = close + 1u;
  }

  return entities;
}

std::string_view trimStepWhitespace(std::string_view value) {
  const size_t start = value.find_first_not_of(" \t\r\n\f\v");
  if (start == std::string_view::npos)
    return {};
  return value.substr(start, value.find_last_not_of(" \t\r\n\f\v") - start + 1);
}

class StepStatementReader {
public:
  StepStatementReader(std::string_view text, std::stop_token stop)
      : text_(text), stop_(stop) {
    if (text_.starts_with("\xef\xbb\xbf"))
      pos_ = 3;
  }

  std::optional<std::string_view> next() {
    withoutComments_.clear();
    size_t start = pos_;
    bool quoted = false;
    bool commented = false;
    while (pos_ < text_.size()) {
      if (pos_ >= checkpoint_) {
        container::util::checkModelImportCancellation(stop_);
        checkpoint_ = pos_ + 4096;
      }
      const size_t current = pos_++;
      const char c = text_[current];
      if (c == '\'') {
        if (quoted && pos_ < text_.size() && text_[pos_] == '\'')
          ++pos_;
        else
          quoted = !quoted;
      } else if (!quoted && c == '/' && pos_ < text_.size() && text_[pos_] == '*') {
        withoutComments_.append(text_.substr(start, current - start));
        withoutComments_.push_back(' ');
        const auto end = text_.find("*/", pos_ + 1);
        if (end == std::string_view::npos)
          throw std::runtime_error("Unterminated IFC STEP comment");
        pos_ = start = end + 2;
        commented = true;
      } else if (!quoted && c == ';') {
        const auto tail = text_.substr(start, current - start);
        if (!commented)
          return trimStepWhitespace(tail);
        withoutComments_.append(tail);
        return trimStepWhitespace(withoutComments_);
      }
    }
    if (quoted || !trimStepWhitespace(text_.substr(start)).empty() ||
        !trimStepWhitespace(withoutComments_).empty())
      throw std::runtime_error("Unterminated IFC STEP statement");
    return std::nullopt;
  }

private:
  std::string_view text_;
  std::stop_token stop_;
  size_t pos_{};
  size_t checkpoint_{};
  std::string withoutComments_;
};

detail::SemanticStep readSemanticStep(std::string_view text,
                                      detail::RetainSemanticStepEntity retain,
                                      std::stop_token stop) {
  container::util::checkModelImportCancellation(stop);
  StepStatementReader reader(text, stop);
  const auto require = [&](std::string_view keyword) {
    const auto statement = reader.next();
    if (!statement || upperAscii(std::string(*statement)) != keyword)
      throw std::runtime_error("Invalid IFC STEP envelope");
  };
  require("ISO-10303-21");
  require("HEADER");
  detail::SemanticStep result;
  size_t valueCount = 0;
  bool closedHeader = false;
  while (const auto row = reader.next()) {
    const auto keyword = upperAscii(std::string(row->substr(0, row->find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789"))));
    if (keyword == "ENDSEC") {
      closedHeader = true;
      break;
    }
    if (keyword != "FILE_SCHEMA")
      continue;
    const auto args = trimStepWhitespace(row->substr(keyword.size()));
    if (!result.schema.empty() || args.empty() || args.front() != '(' ||
        findMatchingParen(args, 0, stop) != args.size() - 1)
      throw std::runtime_error("Invalid IFC FILE_SCHEMA");
    const auto list = ValueParser(args.substr(1, args.size() - 2), stop, &valueCount).parseArguments();
    if (list.list.size() != 1 || list.list.front().kind != StepValue::Kind::List ||
        list.list.front().list.size() != 1 ||
        list.list.front().list.front().kind != StepValue::Kind::String)
      throw std::runtime_error("Invalid IFC FILE_SCHEMA");
    result.schema = upperAscii(list.list.front().list.front().text);
    if (result.schema.size() > 64)
      throw std::runtime_error("Invalid IFC FILE_SCHEMA");
  }
  if (!closedHeader || result.schema.empty())
    throw std::runtime_error("Missing IFC FILE_SCHEMA");
  require("DATA");
  std::unordered_set<uint32_t> ids;
  bool closedData = false;
  while (const auto row = reader.next()) {
    container::util::checkModelImportCancellation(stop);
    if (!row->empty() && row->front() != '#' &&
        upperAscii(std::string(*row)) == "ENDSEC") {
      closedData = true;
      break;
    }
    if (row->empty() || row->front() != '#')
      throw std::runtime_error("Invalid IFC STEP entity statement");
    uint32_t id = 0;
    const auto [afterId, error] = std::from_chars(row->data() + 1, row->data() + row->size(), id);
    if (error != std::errc{} || id == 0)
      throw std::runtime_error("Invalid IFC STEP entity id");
    auto assignment = trimStepWhitespace(row->substr(afterId - row->data()));
    if (assignment.empty() || assignment.front() != '=')
      throw std::runtime_error("Invalid IFC STEP entity assignment");
    assignment = trimStepWhitespace(assignment.substr(1));
    const size_t nameSize = std::ranges::find_if_not(assignment, isIdentChar) - assignment.begin();
    if (nameSize == 0 || nameSize > 128 || assignment.empty() ||
        !std::isalpha(static_cast<unsigned char>(assignment.front())))
      throw std::runtime_error("Invalid IFC STEP entity name");
    auto type = upperAscii(std::string(assignment.substr(0, nameSize)));
    const auto args = trimStepWhitespace(assignment.substr(nameSize));
    if (args.empty() || args.front() != '(' || findMatchingParen(args, 0, stop) != args.size() - 1)
      throw std::runtime_error("Invalid IFC STEP entity argument list");
    if (ids.size() == kMaxSemanticStepEntities || !ids.insert(id).second)
      throw std::runtime_error("IFC STEP contains a duplicate id or exceeds the entity limit");
    if (retain(result.schema, type))
      result.entities.emplace(id, Entity{id, std::move(type),
          ValueParser(args.substr(1, args.size() - 2), stop, &valueCount).parseArguments()});
  }
  if (!closedData)
    throw std::runtime_error("Missing IFC STEP ENDSEC");
  require("END-ISO-10303-21");
  if (reader.next())
    throw std::runtime_error("Unexpected data after IFC STEP terminator");
  return result;
}


const StepValue *argAt(const Entity &entity, size_t index) {
  if (entity.args.kind != StepValue::Kind::List ||
      index >= entity.args.list.size()) {
    return nullptr;
  }
  return &entity.args.list[index];
}

std::span<const StepValue> asList(const StepValue *value) {
  if (value == nullptr || value->kind != StepValue::Kind::List) {
    return {};
  }
  return value->list;
}

std::optional<uint32_t> refValue(const StepValue *value) {
  if (value == nullptr || value->kind != StepValue::Kind::Ref) {
    return std::nullopt;
  }
  return value->ref;
}

std::optional<double> numberValue(const StepValue *value) {
  if (value == nullptr || value->kind != StepValue::Kind::Number) {
    return std::nullopt;
  }
  return value->number;
}

std::optional<std::string> stringValue(const StepValue *value) {
  if (value == nullptr || value->kind != StepValue::Kind::String) {
    return std::nullopt;
  }
  return value->text;
}

std::optional<std::string> scalarLabelValue(const StepValue *value) {
  if (value == nullptr) {
    return std::nullopt;
  }
  switch (value->kind) {
  case StepValue::Kind::String:
    return value->text;
  case StepValue::Kind::Enum:
  case StepValue::Kind::Text:
    if (value->text == "T") {
      return std::string("true");
    }
    if (value->text == "F") {
      return std::string("false");
    }
    return value->text;
  case StepValue::Kind::Number:
    if (std::isfinite(value->number)) {
      return std::to_string(value->number);
    }
    return std::nullopt;
  case StepValue::Kind::List:
    for (const StepValue &item : value->list) {
      if (auto nested = scalarLabelValue(&item); nested && !nested->empty()) {
        return nested;
      }
    }
    return std::nullopt;
  case StepValue::Kind::Omitted:
  case StepValue::Kind::Ref:
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> enumValue(const StepValue *value) {
  if (value == nullptr || value->kind != StepValue::Kind::Enum) {
    return std::nullopt;
  }
  return value->text;
}

std::vector<uint32_t> refList(const StepValue *value) {
  std::vector<uint32_t> refs;
  for (const StepValue &item : asList(value)) {
    if (item.kind == StepValue::Kind::Ref) {
      refs.push_back(item.ref);
    }
  }
  return refs;
}

std::optional<uint32_t> firstRef(const Entity &entity, size_t index) {
  return refValue(argAt(entity, index));
}

struct ReferenceWalkBudget {
  bool visit(size_t depth) {
    if (remaining == 0 || depth >= 64) return false;
    --remaining;
    return true;
  }

  size_t remaining{4096};
};

class IfcModelBuilder {
public:
  IfcModelBuilder(std::unordered_map<uint32_t, Entity> entities,
                  float importScale, std::stop_token stop, ProfileSchema schema,
                  SurfaceRecovery recovery, RevisionSourceEvidence *revision = nullptr)
      : entities_(std::move(entities)),
        importScale_(sanitizeImportScale(importScale)), stop_(stop), profileSchema_(schema),
        recovery_(recovery), revision_(revision) {
    sortedEntityIds_.reserve(entities_.size());
    for (const auto &[id, source] : entities_) {
      checkCancellation();
      sortedEntityIds_.push_back(id);
      if (source.type == "IFCALIGNMENT")
        alignmentIds_.push_back(id);
      if (source.type == "IFCTRIANGULATEDIRREGULARNETWORK")
        hasTerrain_ = true;
    }
    size_t comparisons = 0;
    std::ranges::sort(sortedEntityIds_, [&](uint32_t left, uint32_t right) {
      if ((comparisons++ % 4096u) == 0u)
        checkCancellation();
      return left < right;
    });
    unitMetadata_ = detectLengthUnitMetadata();
    unitScale_ = unitMetadata_.authored
        ? static_cast<float>(unitMetadata_.metersPerUnit) : 1.0f;
    model_.unitMetadata = makeUnitMetadata(unitMetadata_, importScale_);
    model_.semanticUnitContext = detectSemanticUnitContext();
    pointCache_.reserve(entities_.size() / 2u);
    directionCache_.reserve(entities_.size() / 8u);
    axisPlacementCache_.reserve(entities_.size() / 8u);
    localPlacementCache_.reserve(entities_.size() / 8u);
    groupsByItem_.reserve(entities_.size() / 8u);
    boxSolidsByItem_.reserve(entities_.size() / 16u);
    openingsByHostProduct_.reserve(entities_.size() / 32u);
    hostByOpeningProduct_.reserve(entities_.size() / 32u);
    storeyByProduct_.reserve(entities_.size() / 32u);
    materialByProduct_.reserve(entities_.size() / 32u);
    semanticPropertiesByProduct_.reserve(entities_.size() / 32u);
  }

  Model build() {
    cacheStyleColors();
    cacheVoidRelations();
    cacheFillRelations();
    cacheSpaceBoundaryRelations();
    cacheSpatialContainmentRelations();
    cacheMaterialRelations();
    cachePropertyRelations();
    cacheClassificationRelations();
    cacheGroupRelations();
    cacheHierarchyRelations();
    cacheTypeRelations();
    {
      auto precision = shapePrecisions();
      appendTessellatedGeometry(precision);
      appendSweptSolidGeometry(precision);
      if (recovery_ == SurfaceRecovery::Display)
        displayPrecisions_ = std::move(precision);
    }
    appendProductElements();
    appendFallbackElements();
    appendSemanticOpeningBounds();
    if (revision_)
      captureRevisionCoordinateFrame();
    finishImportReport();
    compactDrawableGeometry();
    checkCancellation();
    return std::move(model_);
  }

private:
  void checkCancellation() const {
    container::util::checkModelImportCancellation(stop_);
  }

  const Entity *entity(uint32_t id) const {
    const auto it = entities_.find(id);
    return it == entities_.end() ? nullptr : &it->second;
  }

  glm::vec3 readDirection(uint32_t ref, glm::vec3 fallback) const {
    if (const auto cached = directionCache_.find(ref);
        cached != directionCache_.end()) {
      return cached->second;
    }

    const Entity *direction = entity(ref);
    if (direction == nullptr || direction->type != "IFCDIRECTION") {
      return fallback;
    }
    const auto coords = readNumberList(argAt(*direction, 0));
    if (coords.size() < 2u) {
      return fallback;
    }
    glm::vec3 value(static_cast<float>(coords[0]),
                    static_cast<float>(coords[1]),
                    coords.size() > 2u ? static_cast<float>(coords[2]) : 0.0f);
    if (glm::dot(value, value) <= 1.0e-12f) {
      return fallback;
    }
    value = glm::normalize(value);
    directionCache_[ref] = value;
    return value;
  }

  glm::vec3 readPoint(uint32_t ref, glm::vec3 fallback) const {
    if (const auto cached = pointCache_.find(ref);
        cached != pointCache_.end()) {
      return cached->second;
    }

    const Entity *point = entity(ref);
    if (point == nullptr || point->type != "IFCCARTESIANPOINT") {
      return fallback;
    }
    const auto coords = readNumberList(argAt(*point, 0));
    if (coords.size() < 2u) {
      return fallback;
    }
    const glm::vec3 value{
        static_cast<float>(coords[0]), static_cast<float>(coords[1]),
        coords.size() > 2u ? static_cast<float>(coords[2]) : 0.0f};
    pointCache_[ref] = value;
    return value;
  }

  bool appendIndexedArc(std::vector<glm::vec3> &selected, const glm::vec3 &a,
                        const glm::vec3 &b, const glm::vec3 &c) const {
    const auto ab = glm::dvec3(b) - glm::dvec3(a),
               ac = glm::dvec3(c) - glm::dvec3(a), n = glm::cross(ab, ac);
    const double aa = glm::dot(ab, ab), cc = glm::dot(ac, ac),
                 nn = glm::dot(n, n);
    // IFC specifies a polyline fallback for collinear three-point arcs.
    if (nn <= 1e-20 * aa * cc) {
      selected.insert(selected.end(), {b, c});
      return true;
    }
    const auto center =
        glm::dvec3(a) +
        (cc * glm::cross(n, ab) + aa * glm::cross(ac, n)) / (2 * nn);
    const double radius = glm::length(glm::dvec3(a) - center);
    const auto count = circleSegmentCount(radius);
    if (!count)
      return false;
    const auto u = (glm::dvec3(a) - center) / radius,
               v = glm::normalize(glm::cross(n, u));
    const double period = 2 * std::acos(-1.0);
    const auto angle = [&](const glm::vec3 &p) {
      const auto d = glm::dvec3(p) - center;
      const double value = std::atan2(glm::dot(d, v), glm::dot(d, u));
      return value < 0 ? value + period : value;
    };
    const double middle = angle(b), end = angle(c);
    if (!std::isfinite(middle) || !std::isfinite(end) || middle <= 0 ||
        end <= middle)
      return false;
    double start = 0;
    for (const auto &[last, endpoint] :
         std::array<std::pair<double, glm::vec3>, 2>{{{middle, b}, {end, c}}}) {
      const size_t segments = std::max<size_t>(
          1, static_cast<size_t>(std::ceil(*count * (last - start) / period)));
      if (selected.size() + segments > 65536)
        return false;
      for (size_t i = 1; i <= segments; ++i) {
        const double parameter = start + (last - start) * double(i) / segments;
        selected.push_back(
            i == segments
                ? endpoint
                : glm::vec3(center + radius * (u * std::cos(parameter) +
                                               v * std::sin(parameter))));
      }
      start = last;
    }
    return true;
  }

  enum class PolylineUse { ClosedProfile, Drawable, CenterLine };

  std::vector<glm::vec3> readPolylinePoints(
      uint32_t ref, PolylineUse use = PolylineUse::ClosedProfile) const {
    const Entity *polyline = entity(ref);
    if (polyline == nullptr) {
      return {};
    }

    const bool centerLine = use == PolylineUse::CenterLine;
    const bool renderCurve = use == PolylineUse::Drawable;
    const size_t limit = centerLine ? detail::kMaxIfcCenterLinePoints : 65536;
    std::vector<glm::vec3> points;
    if (polyline->type == "IFCINDEXEDPOLYCURVE") {
      // Omitted Segments means consecutive straight segments. Preserve typed
      // indices to distinguish straight segments from unsupported arc segments.
      const auto *segments = argAt(*polyline, 1);
      if (!segments)
        return {};
      const auto pointsRef = firstRef(*polyline, 0);
      const Entity *pointList = pointsRef ? entity(*pointsRef) : nullptr;
      if (!pointList || (pointList->type != "IFCCARTESIANPOINTLIST2D" &&
                         pointList->type != "IFCCARTESIANPOINTLIST3D"))
        return {};
      const size_t dimension =
          pointList->type == "IFCCARTESIANPOINTLIST2D" ? 2u : 3u;
      const auto tuples = asList(argAt(*pointList, 0));
      if (centerLine && (dimension != 2 || tuples.size() > limit))
        return {};
      for (const auto &tuple : tuples) {
        const auto coords = readNumberList(&tuple);
        if (coords.size() != dimension || asList(&tuple).size() != dimension)
          return {};
        points.emplace_back(
            static_cast<float>(coords[0]), static_cast<float>(coords[1]),
            dimension == 3u ? static_cast<float>(coords[2]) : 0.0f);
      }
      if (renderCurve && points.size() > 65536)
        return {};
      if (segments->kind != StepValue::Kind::Omitted) {
        if (segments->kind != StepValue::Kind::List || segments->list.empty())
          return {};
        if ((renderCurve || centerLine) && segments->list.size() > limit)
          return {};
        std::vector<glm::vec3> selected;
        uint32_t lastIndex = 0;
        for (const auto &segment : segments->list) {
          const bool arc = renderCurve && segment.text == "IFCARCINDEX";
          if ((!arc && segment.text != "IFCLINEINDEX") ||
              segment.list.size() != 1u)
            return {};
          if (centerLine && asList(&segment.list.front()).size() > limit)
            return {};
          const auto indices = readPositiveIndexList(&segment.list.front());
          if (indices.size() < 2u || (arc && indices.size() != 3u) ||
              indices.size() != asList(&segment.list.front()).size())
            return {};
          if (lastIndex != 0 && indices.front() != lastIndex)
            return {};
          for (auto index : indices)
            if (index > points.size())
              return {};
          if (arc) {
            if (lastIndex == 0)
              selected.push_back(points[indices.front() - 1]);
            if (!appendIndexedArc(selected, points[indices[0] - 1],
                                  points[indices[1] - 1],
                                  points[indices[2] - 1]))
              return {};
            if (selected.size() > 65536)
              return {};
            lastIndex = indices.back();
            continue;
          }
          for (size_t i = lastIndex == 0 ? 0u : 1u; i < indices.size(); ++i) {
            if (indices[i] > points.size())
              return {};
            selected.push_back(points[indices[i] - 1u]);
          }
          lastIndex = indices.back();
          if ((renderCurve || centerLine) && selected.size() > limit)
            return {};
        }
        points = std::move(selected);
      }
    } else if (polyline->type == "IFCPOLYLINE") {
      if (centerLine && asList(argAt(*polyline, 0)).size() > limit)
        return {};
      const auto pointRefs = refList(argAt(*polyline, 0));
      if (renderCurve && pointRefs.size() > 65536)
        return {};
      if (pointRefs.size() != asList(argAt(*polyline, 0)).size())
        return {};
      for (const auto pointRef : pointRefs) {
        const Entity *point = entity(pointRef);
        if (!point || point->type != "IFCCARTESIANPOINT")
          return {};
        const auto coords = readNumberList(argAt(*point, 0));
        if (coords.size() < 2u || coords.size() > 3u ||
            coords.size() != asList(argAt(*point, 0)).size() ||
            (centerLine && coords.size() != 2u))
          return {};
        points.push_back(readPoint(pointRef, glm::vec3(0.0f)));
      }
    } else
      return {};
    if (centerLine)
      return points;
    if (!renderCurve && points.size() > 2u &&
        glm::length(points.front() - points.back()) <= 1.0e-5f) {
      points.pop_back();
    }
    points.erase(std::unique(points.begin(), points.end()), points.end());
    return points;
  }

  using ProfileLoops = std::vector<std::vector<glm::vec3>>;

  struct ProfileRegion {
    uint32_t sourceId;
    ProfileLoops loops;
  };

  static std::string profileLabel(const Entity &profile) {
    return profile.type + " #" + std::to_string(profile.id) + ": ";
  }

  std::vector<ProfileRegion>
  readProfileRegions(uint32_t ref, std::string &error, size_t depth = 0,
                     double samplingScale = 1, bool compositeMember = false) const {
    if (depth >= 64 || !std::isfinite(samplingScale) || samplingScale <= 0) {
      error = "Profile #" + std::to_string(ref) +
              ": cyclic/excessive profile references or invalid accumulated scale";
      return {};
    }
    const Entity *profile = entity(ref);
    if (profile == nullptr) {
      error = "Missing profile #" + std::to_string(ref);
      return {};
    }
    if (compositeMember && enumValue(argAt(*profile, 0)) != "AREA") {
      error = profileLabel(*profile) + "a composite area member must have AREA type";
      return {};
    }
    if (profile->type == "IFCCOMPOSITEPROFILEDEF") {
      if (compositeMember || enumValue(argAt(*profile, 0)) != "AREA") {
        error = profileLabel(*profile) + "expected a nonrecursive AREA composite profile";
        return {};
      }
      const auto entries = asList(argAt(*profile, 2));
      constexpr size_t maxMembers = 64;
      if (entries.size() < 2 || entries.size() > maxMembers) {
        error = profileLabel(*profile) + "expected 2 to 64 distinct area members";
        return {};
      }
      std::vector<ProfileRegion> regions;
      regions.reserve(entries.size());
      std::unordered_set<uint32_t> seen;
      size_t vertices = 0;
      for (const auto &entry : entries) {
        checkCancellation();
        const auto child = refValue(&entry);
        if (!child || !seen.insert(*child).second) {
          error = profileLabel(*profile) + "expected distinct area member references";
          return {};
        }
        auto region = readProfileRegions(*child, error, depth + 1, samplingScale, true);
        if (region.empty()) {
          error = profileLabel(*profile) + "member #" + std::to_string(*child) + " failed: " + error;
          return {};
        }
        for (const auto &loop : region.front().loops) {
          constexpr size_t maxVertices = 16384;
          if (loop.size() > maxVertices - vertices) {
            error = profileLabel(*profile) + "composite exceeds the 16384 profile vertex limit";
            return {};
          }
          vertices += loop.size();
        }
        regions.push_back(std::move(region.front()));
      }
      return regions;
    }
    if (profile->type == "IFCDERIVEDPROFILEDEF" ||
        profile->type == "IFCMIRROREDPROFILEDEF") {
      const auto transform =
          detail::readIfcProfileTransform(entities_, ref, error);
      if (!transform)
        return {};
      if (enumValue(argAt(*profile, 0)) != "AREA") {
        error = "Extruded profile must have AREA type";
        return {};
      }
      auto regions = readProfileRegions(transform->parent, error, depth + 1,
                                        samplingScale * transform->maxScale, compositeMember);
      for (auto &region : regions)
        for (auto &loop : region.loops)
          for (auto &p : loop) {
            const glm::vec3 q(glm::dvec3(transform->origin +
                                             transform->x * double(p.x) +
                                             transform->y * double(p.y),
                                         double(p.z)));
            if (!std::isfinite(q.x) || !std::isfinite(q.y) ||
                !std::isfinite(q.z)) {
              error = profileLabel(*profile) + "derived point exceeds renderer coordinate precision";
              return {};
            }
            p = q;
          }
      return regions;
    }
    auto loops = readProfileLoops(*profile, error, samplingScale);
    if (loops.empty()) {
      error = profileLabel(*profile) + (error.empty() ? "unsupported or invalid area profile" : error);
      return {};
    }
    return {{ref, std::move(loops)}};
  }

  ProfileLoops readProfileLoops(const Entity &source, std::string &error,
                                 double samplingScale) const {
    const auto *profile = &source;
    if (profile->type == "IFCCENTERLINEPROFILEDEF") {
      if (enumValue(argAt(*profile, 0)) != "AREA") {
        error = "expected an AREA centerline profile";
        return {};
      }
      const auto thickness = numberValue(argAt(*profile, 3));
      if (!thickness || !std::isfinite(*thickness) || *thickness <= 0) {
        error = "centerline thickness must be finite and positive";
        return {};
      }
      const auto curve = firstRef(*profile, 2);
      if (!curve) {
        error = "missing centerline curve reference";
        return {};
      }
      const auto points = readPolylinePoints(*curve, PolylineUse::CenterLine);
      std::vector<glm::vec3> loop;
      if (points.size() >= 2) {
        loop = detail::makeIfcCenterLineAreaLoop(points, *thickness, error, stop_);
      } else {
        const auto segments = detail::readIfcCenterLineSegments(
            entities_, *curve, unitScale_, projectPlaneAngleScale(), error, stop_);
        if (segments.empty())
          return {};
        const double chordError = .001 / unitScale_ / samplingScale;
        loop = detail::makeIfcCurvedCenterLineAreaLoop(
            segments, *thickness, chordError, error, stop_);
      }
      return loop.empty() ? ProfileLoops{} : ProfileLoops{std::move(loop)};
    }
    if (profile->type == "IFCRECTANGLEHOLLOWPROFILEDEF" ||
        profile->type == "IFCROUNDEDRECTANGLEPROFILEDEF" ||
        profile->type == "IFCELLIPSEPROFILEDEF" ||
        profile->type == "IFCTRAPEZIUMPROFILEDEF") {
      return readExtendedAreaProfile(*profile, error, samplingScale);
    }
    const bool craneRail = profile->type == "IFCCRANERAILASHAPEPROFILEDEF" ||
                           profile->type == "IFCCRANERAILFSHAPEPROFILEDEF";
    if (craneRail || profile->type == "IFCCSHAPEPROFILEDEF" ||
        profile->type == "IFCZSHAPEPROFILEDEF" ||
        profile->type == "IFCTSHAPEPROFILEDEF" ||
        profile->type == "IFCASYMMETRICISHAPEPROFILEDEF") {
      if (enumValue(argAt(*profile, 0)) != "AREA") {
        error = "expected a structural AREA profile";
        return {};
      }
      auto loop = craneRail
                      ? readCraneRailProfile(*profile, error, samplingScale)
                      : readAdditionalStructuralProfile(*profile, error,
                                                        samplingScale);
      if (loop.empty())
        return {};
      ProfileLoops loops{std::move(loop)};
      return placeAreaProfile(*profile, loops, error) ? std::move(loops) : ProfileLoops{};
    }
    if (profile->type == "IFCRECTANGLEPROFILEDEF" ||
        profile->type == "IFCCIRCLEPROFILEDEF" ||
        profile->type == "IFCCIRCLEHOLLOWPROFILEDEF" ||
        profile->type == "IFCLSHAPEPROFILEDEF" ||
        profile->type == "IFCUSHAPEPROFILEDEF" ||
        profile->type == "IFCISHAPEPROFILEDEF") {
      std::vector<std::vector<glm::vec3>> loops;
      if (profile->type == "IFCRECTANGLEPROFILEDEF") {
        const auto width = numberValue(argAt(*profile, 3));
        const auto height = numberValue(argAt(*profile, 4));
        if (!width || !height || *width <= 0 || *height <= 0 ||
            !std::isfinite(*width) || !std::isfinite(*height))
          return {};
        const float x = static_cast<float>(*width * .5);
        const float y = static_cast<float>(*height * .5);
        loops = {{{-x, -y, 0}, {x, -y, 0}, {x, y, 0}, {-x, y, 0}}};
      } else if (profile->type == "IFCCIRCLEPROFILEDEF" ||
                 profile->type == "IFCCIRCLEHOLLOWPROFILEDEF") {
        const auto radius = numberValue(argAt(*profile, 3));
        if (!radius || !std::isfinite(*radius) || *radius <= 0)
          return {};
        const auto segments = circleSegmentCount(*radius, samplingScale);
        if (!segments)
          return {};
        loops.push_back(circleLoop(*radius, *segments));
        if (profile->type == "IFCCIRCLEHOLLOWPROFILEDEF") {
          const auto thickness = numberValue(argAt(*profile, 4));
          if (!thickness || !std::isfinite(*thickness) || *thickness <= 0 ||
              *thickness >= *radius)
            return {};
          loops.push_back(circleLoop(*radius - *thickness, *segments));
        }
      } else {
        auto loop = readStructuralProfile(*profile, samplingScale);
        if (loop.empty())
          return {};
        loops.push_back(std::move(loop));
      }
      glm::vec3 origin(0), xAxis(1, 0, 0), yAxis(0, 1, 0);
      if (const auto positionRef = firstRef(*profile, 2)) {
        const auto *position = entity(*positionRef);
        if (!position || position->type != "IFCAXIS2PLACEMENT2D")
          return {};
        if (const auto originRef = firstRef(*position, 0))
          origin = readPoint(*originRef, glm::vec3(0));
        if (const auto directionRef = firstRef(*position, 1))
          xAxis = readDirection(*directionRef, xAxis);
        if (std::abs(origin.z) > 1e-7f || std::abs(xAxis.z) > 1e-7f)
          return {};
        yAxis = {-xAxis.y, xAxis.x, 0};
      }
      for (auto &loop : loops)
        for (auto &point : loop)
          point = origin + xAxis * point.x + yAxis * point.y;
      return loops;
    }
    if (profile->type == "IFCARBITRARYCLOSEDPROFILEDEF" ||
        profile->type == "IFCARBITRARYPROFILEDEFWITHVOIDS") {
      const auto curveRef = firstRef(*profile, 2);
      if (!curveRef)
        return {};
      std::vector<std::vector<glm::vec3>> loops{
          readProfileCurve(*curveRef, samplingScale)};
      if (profile->type == "IFCARBITRARYPROFILEDEFWITHVOIDS") {
        const auto innerRefs = refList(argAt(*profile, 3));
        if (innerRefs.empty() ||
            innerRefs.size() != asList(argAt(*profile, 3)).size())
          return {};
        for (uint32_t inner : innerRefs)
          loops.push_back(readProfileCurve(inner, samplingScale));
      }
      return loops;
    }
    return {};
  }

  ProfileLoops readExtendedAreaProfile(const Entity &profile, std::string &error,
                                       double samplingScale) const {
    if (enumValue(argAt(profile, 0)) != "AREA") {
      error = "expected an AREA profile";
      return {};
    }
    const auto first = numberValue(argAt(profile, 3));
    const auto second = numberValue(argAt(profile, 4));
    const auto positive = [](const std::optional<double> &value) {
      return value && std::isfinite(*value) && *value > 0;
    };
    if (!positive(first) || !positive(second)) {
      error = "profile dimensions must be finite and positive";
      return {};
    }
    ProfileLoops loops;
    if (profile.type == "IFCELLIPSEPROFILEDEF") {
      // Linear scaling of a sampled unit circle bounds the chord error by
      // the corresponding circular error on the largest semiaxis.
      const auto count = circleSegmentCount(std::max(*first, *second), samplingScale);
      if (!count) {
        error = "ellipse exceeds the profile tessellation budget";
        return {};
      }
      auto &loop = loops.emplace_back();
      loop.reserve(*count);
      for (size_t i = 0; i < *count; ++i) {
        const double angle = 2 * std::acos(-1.0) * double(i) / double(*count);
        loop.emplace_back(float(*first * std::cos(angle)), float(*second * std::sin(angle)), 0);
      }
    } else if (profile.type == "IFCTRAPEZIUMPROFILEDEF") {
      const auto height = numberValue(argAt(profile, 5));
      const auto offset = numberValue(argAt(profile, 6));
      if (!positive(height) || !offset || !std::isfinite(*offset)) {
        error = "trapezium requires positive YDim and finite TopXOffset";
        return {};
      }
      const auto bottomHalf = *first * .5, topLeft = -bottomHalf + *offset;
      const auto halfHeight = *height * .5;
      loops = {{{float(-bottomHalf), float(-halfHeight), 0},
                {float(bottomHalf), float(-halfHeight), 0},
                {float(topLeft + *second), float(halfHeight), 0},
                {float(topLeft), float(halfHeight), 0}}};
    } else {
      const auto appendRounded = [&](double width, double height, double radius) {
        if (!std::isfinite(radius) || radius < 0 || radius > .5 * std::min(width, height)) {
          error = "corner radius must be finite and within the profile half-extents";
          return false;
        }
        const auto count = radius > 0 ? circleSegmentCount(radius, samplingScale) : std::optional<size_t>(0);
        if (!count) {
          error = "corner radius exceeds the profile tessellation budget";
          return false;
        }
        auto loop = detail::makeIfcRoundedRectangleLoop(width, height, radius, *count / 4, error);
        if (loop.empty())
          return false;
        loops.push_back(std::move(loop));
        return true;
      };
      if (profile.type == "IFCROUNDEDRECTANGLEPROFILEDEF") {
        const auto radius = numberValue(argAt(profile, 5));
        if (!positive(radius)) {
          error = "RoundingRadius must be finite and positive";
          return {};
        }
        if (!appendRounded(*first, *second, *radius))
          return {};
      } else {
        const auto wall = numberValue(argAt(profile, 5));
        if (!positive(wall) || *wall >= .5 * std::min(*first, *second)) {
          error = "wall thickness must be positive and less than both half-extents";
          return {};
        }
        const auto optionalRadius = [&](size_t index) -> std::optional<double> {
          const auto *arg = argAt(profile, index);
          return !arg || arg->kind == StepValue::Kind::Omitted ? std::optional<double>(0) : numberValue(arg);
        };
        const auto inner = optionalRadius(6), outer = optionalRadius(7);
        if (!inner || !outer) {
          error = "invalid inner or outer fillet radius";
          return {};
        }
        // Both rings are convex. Their smallest support gap is attained
        // along an axis or the 45-degree diagonal. Check the analytic
        // boundaries before sampling so tangency between samples is rejected.
        const double diagonal = std::sqrt(2.0);
        if (diagonal * *wall <= (diagonal - 1) * (*outer - *inner)) {
          error = "inner profile touches or crosses the rounded exterior";
          return {};
        }
        if (!appendRounded(*first, *second, *outer) ||
            !appendRounded(*first - 2 * *wall, *second - 2 * *wall, *inner))
          return {};
      }
    }
    return placeAreaProfile(profile, loops, error) ? std::move(loops) : ProfileLoops{};
  }

  bool placeAreaProfile(const Entity &profile, ProfileLoops &loops, std::string &error) const {
    glm::dvec2 origin(0), xAxis(1, 0);
    if (const auto *arg = argAt(profile, 2); arg && arg->kind != StepValue::Kind::Omitted) {
      const auto positionRef = refValue(arg);
      const auto *position = positionRef ? entity(*positionRef) : nullptr;
      if (!position || position->type != "IFCAXIS2PLACEMENT2D" ||
          !readProfilePosition(*position, origin, xAxis)) {
        error = "invalid profile placement, expected a finite 2D origin and nonzero 2D direction";
        return false;
      }
    }
    const glm::dvec2 yAxis(-xAxis.y, xAxis.x);
    for (auto &loop : loops) {
      for (auto &point : loop) {
        const auto placed = origin + xAxis * double(point.x) + yAxis * double(point.y);
        point = {float(placed.x), float(placed.y), 0};
        if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
          error = "profile exceeds renderer coordinate precision";
          return false;
        }
      }
    }
    return true;
  }

  bool readProfilePosition(const Entity &position, glm::dvec2 &origin, glm::dvec2 &xAxis) const {
    const auto readPair = [&](size_t index, std::string_view type) -> std::optional<glm::dvec2> {
      const auto ref = firstRef(position, index);
      const auto *node = ref ? entity(*ref) : nullptr;
      if (!node || node->type != type || asList(argAt(*node, 0)).size() != 2)
        return std::nullopt;
      const auto values = readNumberList(argAt(*node, 0));
      if (values.size() != 2 || !std::isfinite(values[0]) || !std::isfinite(values[1]))
        return std::nullopt;
      return glm::dvec2(values[0], values[1]);
    };
    const auto point = readPair(0, "IFCCARTESIANPOINT");
    if (!point)
      return false;
    origin = *point;
    if (const auto *arg = argAt(position, 1); arg && arg->kind != StepValue::Kind::Omitted) {
      const auto direction = readPair(1, "IFCDIRECTION");
      const auto length = direction ? std::hypot(direction->x, direction->y) : 0;
      if (!(length > 0) || !std::isfinite(length))
        return false;
      xAxis = *direction / length;
    }
    return true;
  }

  std::optional<size_t> circleSegmentCount(double radius,
                                           double samplingScale = 1) const {
    // Bound chord sagitta by both 1 mm in authored units and 0.5% of radius.
    // Reject excessive tessellation instead of silently exceeding the budget.
    if (!std::isfinite(radius) || radius <= 0 || unitScale_ <= 0)
      return std::nullopt;
    const double tolerance =
        std::min(radius * .005, .001 / unitScale_ / samplingScale);
    const double angle = std::acos(1.0 - tolerance / radius);
    const double count = std::ceil(std::acos(-1.0) / angle / 4.0) * 4.0;
    if (!std::isfinite(count) || count > 4096)
      return std::nullopt;
    return std::max(size_t(16), static_cast<size_t>(count));
  }

  static std::vector<glm::vec3> circleLoop(double radius, size_t segments) {
    std::vector<glm::vec3> points;
    points.reserve(segments);
    for (size_t i = 0; i < segments; ++i) {
      const double angle = 2.0 * std::acos(-1.0) * double(i) / double(segments);
      points.emplace_back(static_cast<float>(radius * std::cos(angle)),
                          static_cast<float>(radius * std::sin(angle)), 0);
    }
    return points;
  }

  std::vector<glm::vec3> readStructuralProfile(const Entity &profile,
                                               double samplingScale = 1) const {
    const bool angle = profile.type == "IFCLSHAPEPROFILEDEF";
    const bool channel = profile.type == "IFCUSHAPEPROFILEDEF";
    const auto dimension = [&](size_t index,
                               std::optional<double> fallback = std::nullopt) {
      const auto *value = argAt(profile, index);
      return !value || value->kind == StepValue::Kind::Omitted
                 ? fallback
                 : numberValue(value);
    };
    const auto depth = dimension(angle || channel ? 3 : 4);
    const auto width =
        dimension(angle || channel ? 4 : 3, angle ? depth : std::nullopt);
    const auto web = dimension(5), flange = angle ? web : dimension(6);
    const auto fillet = dimension(angle ? 6 : 7, 0);
    const auto edge = dimension(angle ? 7 : 8, 0);
    const auto slope = dimension(angle ? 8 : 9, 0);
    for (const auto &value : {depth, width, web, flange, fillet, edge, slope})
      if (!value || !std::isfinite(*value))
        return {};
    if (*depth <= 0 || *width <= 0 || *web <= 0 || *flange <= 0 ||
        *fillet < 0 || *edge < 0 || *web >= *width ||
        (angle ? *flange >= *depth : *flange * 2 >= *depth))
      return {};
    const double w = *width / 2, h = *depth / 2, tw = *web, tf = *flange;
    const auto angleScale = projectPlaneAngleScale();
    if (*slope != 0 && !angleScale)
      return {};
    const double radians = *slope * angleScale.value_or(1);
    if (!std::isfinite(radians) || std::abs(radians) >= std::acos(-1.0) / 2)
      return {};
    const double taper = std::tan(radians);
    std::vector<glm::dvec2> corners;
    std::vector<double> radii;
    if (angle) {
      // Leg thickness is measured where the inner faces meet the profile
      // coordinate axes. Intersect y = -h + tf - x*taper and
      // x = -w + tw - y*taper, rather than offsetting their common corner.
      const double denominator = 1 - taper * taper;
      if (std::abs(denominator) <= 1e-10)
        return {};
      const double a = -w + tw, b = -h + tf;
      const glm::dvec2 junction((a - taper * b) / denominator,
                                (b - taper * a) / denominator);
      const double horizontalTip = b - w * taper;
      const double verticalTip = a - h * taper;
      if (horizontalTip <= -h || horizontalTip >= h || verticalTip <= -w ||
          verticalTip >= w || junction.x <= -w || junction.x >= w ||
          junction.y <= -h || junction.y >= h)
        return {};
      corners = {{-w, -h}, {w, -h},          {w, horizontalTip},
                 junction, {verticalTip, h}, {-w, h}};
      radii = {0, 0, *edge, *fillet, *edge, 0};
    } else if (channel) {
      // Channel flange thickness is measured at x = 0.
      const double tip = tf - w * taper, root = tf + (w - tw) * taper;
      if (tip <= 0 || tip >= h || root <= 0 || root >= h)
        return {};
      corners = {{-w, -h},
                 {w, -h},
                 {w, -h + tip},
                 {-w + tw, -h + root},
                 {-w + tw, h - root},
                 {w, h - tip},
                 {w, h},
                 {-w, h}};
      radii = {0, 0, *edge, *fillet, *fillet, *edge, 0, 0};
    } else {
      // Symmetric I profiles specify flange thickness at the free edges.
      const double root = tf + (w - tw / 2) * taper;
      if (root <= 0 || root >= h)
        return {};
      corners = {{-w, -h},
                 {w, -h},
                 {w, -h + tf},
                 {tw / 2, -h + root},
                 {tw / 2, h - root},
                 {w, h - tf},
                 {w, h},
                 {-w, h},
                 {-w, h - tf},
                 {-tw / 2, h - root},
                 {-tw / 2, -h + root},
                 {-w, -h + tf}};
      radii = {0, 0, *edge, *fillet, *fillet, *edge,
               0, 0, *edge, *fillet, *fillet, *edge};
    }
    std::string error;
    return sampleStructuralProfile({std::move(corners), std::move(radii)}, samplingScale, error);
  }

  std::vector<glm::vec3> readCraneRailProfile(
      const Entity &profile, std::string &error, double samplingScale) const {
    const bool typeA = profile.type == "IFCCRANERAILASHAPEPROFILEDEF";
    if (profileSchema_ != ProfileSchema::Ifc2x3) {
      error = "crane rail profiles require an IFC2X3 FILE_SCHEMA";
      return {};
    }
    if (profile.args.list.size() != (typeA ? 15u : 12u) ||
        !firstRef(profile, 2)) {
      error = "invalid IFC2X3 crane rail fields or missing 2D placement";
      return {};
    }

    const auto length = [&](size_t index, std::string_view name,
                            bool optional = false) {
      const auto *arg = argAt(profile, index);
      if (optional && arg->kind == StepValue::Kind::Omitted)
        return 0.;
      const auto value = numberValue(arg);
      if (value && std::isfinite(*value) && *value > 0)
        return *value;
      if (error.empty())
        error = std::string(name) + " must be a finite positive length";
      return 0.;
    };
    const double height = length(3, "OverallHeight");
    const double headWidth = length(typeA ? 6 : 4, "HeadWidth");
    const double radius = length(5, "Radius", true);
    const size_t head = typeA ? 7 : 6;
    const double innerHeadDepth = length(head, "HeadDepth2");
    const double outerHeadDepth = length(head + 1, "HeadDepth3");
    const double webWidth = length(head + 2, "WebThickness");
    const size_t base = typeA ? 11 : 9;
    const double outerBaseDepth = length(base, "BaseDepth1");
    const double innerBaseDepth = length(base + 1, "BaseDepth2");
    const double baseWidth = typeA ? length(4, "BaseWidth2") : headWidth;
    const double middleBaseWidth = typeA ? length(10, "BaseWidth4") : 0.;
    const double middleBaseDepth = typeA ? length(13, "BaseDepth3") : 0.;
    // In IFC2X3 this value describes mass properties rather than placement.
    length(typeA ? 14 : 11, "CentreOfGravityInY", true);
    if (!error.empty())
      return {};
    if (!(webWidth < headWidth && webWidth < baseWidth &&
          outerHeadDepth <= innerHeadDepth && outerBaseDepth <= innerBaseDepth &&
          innerHeadDepth < height - innerBaseDepth)) {
      error = "crane rail head, web and base stations overlap or are reversed";
      return {};
    }
    if (typeA && !(webWidth < middleBaseWidth && middleBaseWidth < baseWidth &&
                   outerBaseDepth <= middleBaseDepth &&
                   middleBaseDepth <= innerBaseDepth)) {
      error = "BaseWidth4 and BaseDepth3 must locate the intermediate base station";
      return {};
    }

    const double halfHeight = height / 2.;
    const double halfHead = headWidth / 2.;
    const double halfBase = baseWidth / 2.;
    const double halfWeb = webWidth / 2.;
    if (radius > std::min(halfHead, outerHeadDepth)) {
      error = "crane rail crown Radius exceeds the head half-width or depth";
      return {};
    }
    // The IFC2X3 drawings locate the shoulder and foot stations but give
    // no other curve dimensions. Join these stations by straight segments.
    detail::IfcStructuralAreaShape outline;
    outline.corners.reserve(typeA ? 14 : 12);
    outline.corners.emplace_back(halfBase, -halfHeight);
    outline.corners.emplace_back(halfBase, -halfHeight + outerBaseDepth);
    if (typeA)
      outline.corners.emplace_back(middleBaseWidth / 2.,
                                   -halfHeight + middleBaseDepth);
    outline.corners.emplace_back(halfWeb, -halfHeight + innerBaseDepth);
    outline.corners.emplace_back(halfWeb, halfHeight - innerHeadDepth);
    outline.corners.emplace_back(halfHead, halfHeight - outerHeadDepth);
    outline.corners.emplace_back(halfHead, halfHeight);
    const size_t rightCount = outline.corners.size();
    for (size_t i = rightCount; i > 0; --i) {
      const auto station = outline.corners[i - 1];
      outline.corners.emplace_back(-station.x, station.y);
    }
    outline.radii.resize(outline.corners.size());
    outline.radii[rightCount - 1] = radius;
    outline.radii[rightCount] = radius;
    return sampleStructuralProfile(outline, samplingScale, error);
  }

  std::vector<glm::vec3> readAdditionalStructuralProfile(
      const Entity &profile, std::string &error, double samplingScale) const {
    const auto specified = [&](size_t index) {
      const auto *arg = argAt(profile, index);
      return arg && arg->kind != StepValue::Kind::Omitted;
    };
    const auto value = [&](size_t index, std::string_view name,
                           std::optional<double> fallback = std::nullopt) {
      const auto number = specified(index) ? numberValue(argAt(profile, index)) : fallback;
      if (!number || !std::isfinite(*number)) {
        if (error.empty())
          error = std::string(name) + " must be a finite number";
        return 0.0;
      }
      return *number;
    };
    const auto slope = [&](size_t index, std::string_view name) {
      const auto angle = value(index, name, 0);
      if (angle == 0)
        return 0.0;
      const auto angleScale = projectPlaneAngleScale();
      const double radians = angle * angleScale.value_or(1.0);
      if (!angleScale || !std::isfinite(radians) ||
          std::abs(radians) >= std::acos(-1.0) * .5) {
        if (error.empty())
          error = std::string(name) + " must resolve to a finite angle between -90 and 90 degrees";
        return 0.0;
      }
      return radians;
    };
    std::optional<detail::IfcStructuralAreaShape> shape;
    if (profile.type == "IFCASYMMETRICISHAPEPROFILEDEF") {
      const size_t fields = profile.args.list.size();
      const bool legacy = profileSchema_ == ProfileSchema::Ifc2x3;
      if (fields > (legacy ? 12u : 15u)) {
        error = "asymmetric I profile has unexpected flange fields for the declared schema";
        return {};
      }
      if (profileSchema_ == ProfileSchema::Unspecified && fields == 12 && specified(11)) {
        error = "ambiguous centroid or bottom edge radius; declare an IFC2X3 or IFC4 FILE_SCHEMA";
        return {};
      }
      const double depth = value(4, "OverallDepth"), web = value(5, "WebThickness");
      detail::IfcAsymmetricIFlange bottom{
          value(3, "BottomFlangeWidth"), value(6, "BottomFlangeThickness"),
          value(7, "BottomFlangeFilletRadius", 0), 0, 0};
      detail::IfcAsymmetricIFlange top{
          value(8, "TopFlangeWidth"), value(9, "TopFlangeThickness", bottom.thickness),
          value(10, "TopFlangeFilletRadius", legacy ? bottom.filletRadius : 0), 0, 0};
      if (!legacy) {
        bottom.edgeRadius = value(11, "BottomFlangeEdgeRadius", 0);
        bottom.slopeRadians = slope(12, "BottomFlangeSlope");
        top.edgeRadius = value(13, "TopFlangeEdgeRadius", 0);
        top.slopeRadians = slope(14, "TopFlangeSlope");
      }
      if (error.empty())
        shape = detail::makeIfcAsymmetricIShapeArea(depth, web, bottom, top, error);
    } else {
      const auto depth = value(3, "Depth");
      const bool channel = profile.type == "IFCCSHAPEPROFILEDEF";
      const auto width = value(4, channel ? "Width" : "FlangeWidth");
      const auto web = value(5, channel ? "WallThickness" : "WebThickness");
      const auto flange = value(6, channel ? "Girth" : "FlangeThickness");
      const auto root = value(7, channel ? "InternalFilletRadius" : "FilletRadius", 0);
      if (channel) {
        if (error.empty())
          shape = detail::makeIfcCShapeArea(
              depth, width, web, flange,
              specified(7) || profileSchema_ == ProfileSchema::Ifc2x3 ? std::optional(root) : std::nullopt,
              error);
      } else {
        const auto flangeEdge = value(8, profile.type == "IFCZSHAPEPROFILEDEF" ? "EdgeRadius" : "FlangeEdgeRadius", 0);
        if (profile.type == "IFCZSHAPEPROFILEDEF") {
          if (error.empty())
            shape = detail::makeIfcZShapeArea(depth, width, web, flange, root, flangeEdge, error);
        } else {
          const auto webEdge = value(9, "WebEdgeRadius", 0);
          const auto webSlope = slope(10, "WebSlope");
          const auto flangeSlope = slope(11, "FlangeSlope");
          if (error.empty())
            shape = makeTShapeArea(depth, width, web, flange, root, flangeEdge, webEdge,
                                   webSlope, flangeSlope, error);
        }
      }
    }
    return shape ? sampleStructuralProfile(*shape, samplingScale, error) : std::vector<glm::vec3>{};
  }

  static std::optional<detail::IfcStructuralAreaShape> makeTShapeArea(
      double depth, double width, double web, double flange, double rootRadius,
      double flangeRadius, double webRadius, double webSlope, double flangeSlope,
      std::string &error) {
    if (depth <= 0 || width <= 0 || web <= 0 || web >= width || flange <= 0 || flange >= depth) {
      error = "T profile needs positive dimensions, WebThickness < FlangeWidth and FlangeThickness < Depth";
      return std::nullopt;
    }
    if (rootRadius < 0 || flangeRadius < 0 || webRadius < 0) {
      error = "T profile fillet and edge radii must be nonnegative";
      return std::nullopt;
    }
    // In the buildingSMART section diagram the web thickness is taken at
    // y=0 and the flange thickness is taken a quarter-width in from a tip.
    // Solve the two inner faces together before fitting their root fillet.
    const double halfWidth = width / 2, halfDepth = depth / 2;
    const double webTaper = std::tan(webSlope), flangeTaper = std::tan(flangeSlope);
    const double flangeIntercept = halfDepth - flange - (halfWidth / 2) * flangeTaper;
    const double denominator = 1 - webTaper * flangeTaper;
    if (std::abs(denominator) < 1e-10) {
      error = "T profile web and flange faces are nearly parallel";
      return std::nullopt;
    }
    const double rootY = (flangeIntercept + web * .5 * flangeTaper) / denominator;
    const double rootX = web * .5 + rootY * webTaper;
    const double toeX = web * .5 - halfDepth * webTaper;
    const double tipY = flangeIntercept + halfWidth * flangeTaper;
    if (!std::isfinite(rootX) || !std::isfinite(rootY) ||
        !(0 < rootX && rootX < halfWidth && 0 < toeX && toeX < halfWidth &&
          -halfDepth < rootY && rootY < halfDepth && -halfDepth < tipY && tipY < halfDepth)) {
      error = "T profile slopes collapse or invert the flange, web or junction";
      return std::nullopt;
    }
    return detail::IfcStructuralAreaShape{
        {{toeX, -halfDepth}, {rootX, rootY}, {halfWidth, tipY}, {halfWidth, halfDepth},
         {-halfWidth, halfDepth}, {-halfWidth, tipY}, {-rootX, rootY}, {-toeX, -halfDepth}},
        {webRadius, rootRadius, flangeRadius, 0, 0, flangeRadius, rootRadius, webRadius}};
  }

  std::vector<glm::vec3> sampleStructuralProfile(const detail::IfcStructuralAreaShape &shape,
                                                 double samplingScale, std::string &error) const {
    const auto &corners = shape.corners;
    const auto &radii = shape.radii;
    std::vector<double> tangentDistance(corners.size(), 0);
    for (size_t i = 0; i < corners.size(); ++i) {
      if (radii[i] == 0)
        continue;
      const auto toPrevious = glm::normalize(
          corners[(i + corners.size() - 1) % corners.size()] - corners[i]);
      const auto toNext =
          glm::normalize(corners[(i + 1) % corners.size()] - corners[i]);
      const double halfAngle =
          std::acos(std::clamp(glm::dot(toPrevious, toNext), -1.0, 1.0)) / 2;
      tangentDistance[i] = radii[i] / std::tan(halfAngle);
      if (!std::isfinite(tangentDistance[i])) {
        error = "fillet cannot fit a degenerate corner";
        return {};
      }
    }
    std::vector<std::optional<glm::dvec2>> tangentJoins(corners.size());
    for (size_t i = 0; i < corners.size(); ++i) {
      const size_t next = (i + 1) % corners.size();
      const double extent = glm::length(corners[next] - corners[i]);
      const double used = tangentDistance[i] + tangentDistance[next];
      const double remaining = extent - used;
      const double roundoff = 64 * std::numeric_limits<double>::epsilon() *
                              std::max(extent, used);
      if (!(extent > 0) || !std::isfinite(extent) || !std::isfinite(used) ||
          remaining < -roundoff) {
        error = "fillet or edge radii overlap on a profile edge";
        return {};
      }
      // At equality the two ends share one point and there is no straight
      // span. An unrounded corner is the meeting point when one trim is zero.
      if (used > 0 && remaining <= roundoff)
        tangentJoins[i] = glm::mix(corners[i], corners[next],
                                  tangentDistance[i] / used);
    }
    std::vector<glm::vec3> loop;
    for (size_t i = 0; i < corners.size(); ++i) {
      checkCancellation();
      const auto &corner = corners[i];
      const size_t previous = (i + corners.size() - 1) % corners.size();
      const auto &startJoin = tangentJoins[previous];
      if (radii[i] == 0) {
        if (!startJoin)
          loop.emplace_back(corner.x, corner.y, 0);
        continue;
      }
      const auto incoming = glm::normalize(corners[previous] - corner);
      const auto outgoing =
          glm::normalize(corners[(i + 1) % corners.size()] - corner);
      const auto a = startJoin.value_or(corner + incoming * tangentDistance[i]);
      const auto b =
          tangentJoins[i].value_or(corner + outgoing * tangentDistance[i]);
      const auto center =
          corner +
          glm::normalize(incoming + outgoing) *
              (radii[i] / std::sqrt((1 - glm::dot(incoming, outgoing)) / 2));
      const auto va = a - center, vb = b - center;
      const double start = std::atan2(va.y, va.x);
      const double sweep =
          std::atan2(va.x * vb.y - va.y * vb.x, glm::dot(va, vb));
      const auto circleSegments = circleSegmentCount(radii[i], samplingScale);
      if (!circleSegments) {
        error = "fillet exceeds the profile tessellation budget";
        return {};
      }
      const size_t segments = std::max(
          size_t(1), size_t(std::ceil(*circleSegments * std::abs(sweep) /
                                      (2 * std::acos(-1.0)))));
      for (size_t j = startJoin ? 1 : 0; j <= segments; ++j) {
        // Use the computed tangent endpoints exactly to retain shared topology.
        const auto point =
            j == 0 ? a
            : j == segments
                ? b
                : center + glm::dvec2(
                               std::cos(start + sweep * double(j) / segments),
                               std::sin(start + sweep * double(j) / segments)) *
                               radii[i];
        loop.emplace_back(point.x, point.y, 0);
      }
    }
    return loop;
  }

  std::vector<glm::vec3> readPointList3D(uint32_t ref,
                                         glm::vec3 *terrainOrigin = nullptr) const {
    const Entity *pointList = entity(ref);
    if (pointList == nullptr || pointList->type != "IFCCARTESIANPOINTLIST3D") {
      return {};
    }

    std::vector<glm::vec3> points;
    for (const StepValue &tuple : asList(argAt(*pointList, 0))) {
      const auto coords = readNumberList(&tuple);
      // Never shift subsequent one-based indices by dropping an invalid row.
      if (coords.size() != 3u || asList(&tuple).size() != 3u)
        return {};
      const glm::dvec3 point(coords[0], coords[1], coords[2]);
      // A projected northing can round distinct TIN vertices to the same
      // float. Subtract a float-exact anchor before conversion when spacing
      // at this site exceeds one millimetre in the project's length unit.
      if (terrainOrigin && points.empty() &&
          std::max({std::abs(point.x), std::abs(point.y), std::abs(point.z)}) *
                  std::numeric_limits<float>::epsilon() * unitScale_ > .001)
        *terrainOrigin = glm::vec3(point);
      points.emplace_back(terrainOrigin ? point - glm::dvec3(*terrainOrigin) : point);
    }
    return points;
  }

  static std::vector<double> readNumberList(const StepValue *value) {
    std::vector<double> numbers;
    for (const StepValue &item : asList(value)) {
      if (item.kind == StepValue::Kind::Number && std::isfinite(item.number)) {
        numbers.push_back(item.number);
      }
    }
    return numbers;
  }

  static std::vector<uint32_t> readPositiveIndexList(const StepValue *value) {
    std::vector<uint32_t> indices;
    for (const StepValue &item : asList(value)) {
      if (item.kind != StepValue::Kind::Number || !std::isfinite(item.number) ||
          item.number < 1.0 ||
          item.number >
              static_cast<double>(std::numeric_limits<uint32_t>::max())) {
        continue;
      }
      const double rounded = std::round(item.number);
      if (std::abs(item.number - rounded) <= 1.0e-6) {
        indices.push_back(static_cast<uint32_t>(rounded));
      }
    }
    return indices;
  }

  struct TriangleVertices {
    std::array<glm::vec3, 3> positions{};
    std::optional<std::array<glm::vec3, 3>> normals;
    std::array<uint32_t, 3> sourceVertexIds{};
  };
  // Reuse construction/validation topology within a single manufactured shell
  // or extrusion region. The caller owns the scope and the global ID counter
  // for the representation so separate components never share handles.
  static void assignSurfaceVertexIds(
      std::span<TriangleVertices> triangles,
      std::map<std::array<float, 3>, uint32_t> &vertices,
      uint32_t &nextVertexId) {
    for (auto &triangle : triangles) {
      for (size_t corner = 0; corner < 3; ++corner) {
        const auto &p = triangle.positions[corner];
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
          continue;
        auto [vertex, inserted] = vertices.try_emplace(
            std::array{p.x, p.y, p.z}, nextVertexId);
        if (inserted) ++nextVertexId;
        triangle.sourceVertexIds[corner] = vertex->second;
      }
    }
  }
  using AxisIndex = glm::vec3::length_type;

  static glm::vec3 safeNormal(const glm::vec3 &a, const glm::vec3 &b,
                              const glm::vec3 &c) {
    const glm::dvec3 normal = glm::cross(glm::dvec3(b) - glm::dvec3(a),
                                         glm::dvec3(c) - glm::dvec3(a));
    const double len2 = glm::dot(normal, normal);
    if (!std::isfinite(len2) || len2 <= 0) {
      return {0.0f, 1.0f, 0.0f};
    }
    return glm::vec3(normal / std::sqrt(len2));
  }

  static glm::vec3 safeTangent(const glm::vec3 &a, const glm::vec3 &b,
                               const glm::vec3 &normal) {
    glm::vec3 tangent = b - a;
    tangent -= normal * glm::dot(normal, tangent);
    float len2 = glm::dot(tangent, tangent);
    if (!std::isfinite(len2) || len2 <= 1.0e-12f) {
      const glm::vec3 axis = std::abs(normal.y) < 0.999f
                                 ? glm::vec3(0.0f, 1.0f, 0.0f)
                                 : glm::vec3(1.0f, 0.0f, 0.0f);
      tangent = glm::cross(axis, normal);
      len2 = glm::dot(tangent, tangent);
    }
    if (!std::isfinite(len2) || len2 <= 1.0e-12f) {
      return {1.0f, 0.0f, 0.0f};
    }
    return tangent * (1.0f / std::sqrt(len2));
  }

  static Vertex makeVertex(const glm::vec3 &position, const glm::vec3 &normal,
                           const glm::vec3 &tangent) {
    Vertex vertex{};
    vertex.position = position;
    vertex.normal = normal;
    vertex.tangent = glm::vec4(tangent, 1.0f);
    return vertex;
  }

  static uint32_t packColor(glm::vec4 color) {
    auto pack = [](float component) {
      return static_cast<uint32_t>(
          std::clamp(std::lround(component * 255.0f), 0l, 255l));
    };
    return pack(color.r) | (pack(color.g) << 8u) | (pack(color.b) << 16u) |
           (pack(color.a) << 24u);
  }

  static glm::vec4 defaultColor() { return {0.8f, 0.82f, 0.86f, 1.0f}; }

  static glm::vec4 sanitizeColor(glm::vec4 color) {
    color.r = std::clamp(color.r, 0.0f, 1.0f);
    color.g = std::clamp(color.g, 0.0f, 1.0f);
    color.b = std::clamp(color.b, 0.0f, 1.0f);
    color.a = std::clamp(color.a, 0.0f, 1.0f);
    return color;
  }

  LengthUnitMetadata detectLengthUnitMetadata() const {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *unit = entity(id);
      if (unit == nullptr || unit->type != "IFCSIUNIT") {
        continue;
      }
      const auto unitType = enumValue(argAt(*unit, 1));
      const auto unitName = enumValue(argAt(*unit, 3));
      if (!unitType.has_value() || *unitType != "LENGTHUNIT" ||
          !unitName.has_value() || *unitName != "METRE") {
        continue;
      }
      const auto prefix = enumValue(argAt(*unit, 2));
      LengthUnitMetadata metadata{};
      metadata.authored = true;
      metadata.sourceUnits = ifcSiLengthUnitLabel(prefix);
      if (!prefix.has_value()) {
        metadata.metersPerUnit = 1.0;
        return metadata;
      }
      if (*prefix == "MILLI") {
        metadata.metersPerUnit = 0.001;
        return metadata;
      }
      if (*prefix == "CENTI") {
        metadata.metersPerUnit = 0.01;
        return metadata;
      }
      if (*prefix == "DECI") {
        metadata.metersPerUnit = 0.1;
        return metadata;
      }
      if (*prefix == "KILO") {
        metadata.metersPerUnit = 1000.0;
        return metadata;
      }
      metadata.metersPerUnit = 1.0;
      return metadata;
    }
    return {};
  }

  static LengthUnitMetadata semanticSiLengthUnit(const Entity &unit) {
    if (enumValue(argAt(unit, 3)) != "METRE")
      return {};
    const auto *prefix = argAt(unit, 2);
    if (prefix && prefix->kind == StepValue::Kind::Omitted)
      return {true, 1.0, "metre"};
    if (!prefix || prefix->kind != StepValue::Kind::Enum)
      return {};

    struct Prefix {
      std::string_view name;
      double scale;
      std::string_view unitLabel;
    };
    static constexpr Prefix prefixes[]{
        {"EXA", 1e18, "exametre"}, {"PETA", 1e15, "petametre"},
        {"TERA", 1e12, "terametre"}, {"GIGA", 1e9, "gigametre"},
        {"MEGA", 1e6, "megametre"}, {"KILO", 1e3, "kilometre"},
        {"HECTO", 1e2, "hectometre"}, {"DECA", 1e1, "decametre"},
        {"DECI", 1e-1, "decimetre"}, {"CENTI", 1e-2, "centimetre"},
        {"MILLI", 1e-3, "millimetre"}, {"MICRO", 1e-6, "micrometre"},
        {"NANO", 1e-9, "nanometre"}, {"PICO", 1e-12, "picometre"},
        {"FEMTO", 1e-15, "femtometre"}, {"ATTO", 1e-18, "attometre"}};
    for (const auto &known : prefixes) {
      if (known.name == prefix->text)
        return {true, known.scale, std::string(known.unitLabel)};
    }
    return {};
  }

  LengthUnitMetadata semanticLengthUnit(const Entity &unit, size_t depth = 0) const {
    if (depth > 4 || enumValue(argAt(unit, 1)) != "LENGTHUNIT")
      return {};
    if (unit.type == "IFCSIUNIT")
      return semanticSiLengthUnit(unit);
    if (unit.type != "IFCCONVERSIONBASEDUNIT")
      return {};

    const auto factorRef = firstRef(unit, 3);
    const auto *measure = factorRef ? entity(*factorRef) : nullptr;
    if (!measure || measure->type != "IFCMEASUREWITHUNIT")
      return {};
    const auto *value = argAt(*measure, 0);
    const auto factor = numberValue(
        value && value->kind == StepValue::Kind::List && value->list.size() == 1
            ? &value->list.front()
            : value);
    const auto baseRef = firstRef(*measure, 1);
    const auto *baseUnit = baseRef ? entity(*baseRef) : nullptr;
    if (!baseUnit || !factor || !std::isfinite(*factor) || *factor <= 0.0)
      return {};
    const auto base = semanticLengthUnit(*baseUnit, depth + 1);
    const double scale = base.metersPerUnit * *factor;
    if (!base.authored || !std::isfinite(scale) || scale <= 0.0)
      return {};
    return {true, scale, stringValue(argAt(unit, 2)).value_or("conversion-based IFC length")};
  }

  dotbim::SemanticUnitContext detectSemanticUnitContext() const {
    const Entity *assignment = nullptr;
    for (const uint32_t id : sortedEntityIds_) {
      checkCancellation();
      const auto *project = entity(id);
      if (project->type != "IFCPROJECT")
        continue;
      const auto assignmentRef = firstRef(*project, 8);
      const auto *candidate = assignmentRef ? entity(*assignmentRef) : nullptr;
      if (!candidate || candidate->type != "IFCUNITASSIGNMENT")
        return {.provenance = "missing IFC project unit assignment"};
      if (assignment && assignment != candidate)
        return {.provenance = "ambiguous IFC project unit assignments"};
      assignment = candidate;
    }

    const Entity *lengthUnit = nullptr;
    if (assignment) {
      for (const auto &reference : asList(argAt(*assignment, 0))) {
        checkCancellation();
        const auto ref = refValue(&reference);
        const auto *unit = ref ? entity(*ref) : nullptr;
        if (!unit)
          return {.provenance = "invalid IFC project unit assignment"};
        if (enumValue(argAt(*unit, 1)) != "LENGTHUNIT")
          continue;
        if (lengthUnit)
          return {.provenance = "ambiguous IFC project length units"};
        lengthUnit = unit;
      }
    } else {
      // Small standalone geometry fixtures can omit IfcProject. Do not infer
      // the length unit from the SI base of an unassigned conversion unit.
      for (const uint32_t id : sortedEntityIds_) {
        checkCancellation();
        const auto *unit = entity(id);
        if (enumValue(argAt(*unit, 1)) != "LENGTHUNIT")
          continue;
        if (lengthUnit || unit->type != "IFCSIUNIT")
          return {.provenance = "ambiguous or unsupported unassigned IFC length units"};
        lengthUnit = unit;
      }
    }
    if (!lengthUnit)
      return {.provenance = "missing IFC length unit"};

    const auto sourceUnit = semanticLengthUnit(*lengthUnit);
    if (!sourceUnit.authored)
      return {.provenance = "unsupported IFC length unit"};
    return {sourceUnit.metersPerUnit,
            sourceUnit.metersPerUnit / model_.unitMetadata.effectiveImportScale,
            sourceUnit.sourceUnits,
            assignment ? "IFCPROJECT.UnitsInContext" : "sole unassigned IFC SI length unit"};
  }

  void captureRevisionCoordinateFrame() {
    const Entity *operation = nullptr;
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const auto *candidate = entity(id);
      if (candidate->type == "IFCPROPERTYSET" &&
          upperAscii(stringValue(argAt(*candidate, 2)).value_or("")) == "EPSET_MAPCONVERSION") {
        revision_->coordinateDiagnostic = "Legacy IFC property-based map conversion is unsupported.";
        return;
      }
      if (candidate->type != "IFCMAPCONVERSION" &&
          candidate->type != "IFCMAPCONVERSIONSCALED" &&
          candidate->type != "IFCRIGIDOPERATION")
        continue;
      if (operation || candidate->type != "IFCMAPCONVERSION") {
        revision_->coordinateDiagnostic = "The IFC uses multiple or unsupported map coordinate operations.";
        return;
      }
      operation = candidate;
    }
    if (!operation)
      return;

    const auto contextId = firstRef(*operation, 0);
    const auto targetId = firstRef(*operation, 1);
    const auto *context = contextId ? entity(*contextId) : nullptr;
    const auto *target = targetId ? entity(*targetId) : nullptr;
    if (!context || context->type != "IFCGEOMETRICREPRESENTATIONCONTEXT" ||
        numberValue(argAt(*context, 2)) != 3 ||
        !target || target->type != "IFCPROJECTEDCRS") {
      revision_->coordinateDiagnostic = "The IFC map conversion requires a 3D context and projected CRS.";
      return;
    }
    const auto crsName = stringValue(argAt(*target, 0));
    const auto wcsId = firstRef(*context, 4);
    const auto wcs = wcsId ? semanticAxisPlacement(*wcsId) : std::nullopt;
    const auto projectUnit = model_.semanticUnitContext->sourceMetersPerUnit;
    std::optional<double> mapUnit = projectUnit;
    if (const auto unitId = firstRef(*target, 6)) {
      const auto *unit = entity(*unitId);
      const auto physical = unit ? semanticLengthUnit(*unit) : LengthUnitMetadata{};
      mapUnit = physical.authored ? std::optional{physical.metersPerUnit} : std::nullopt;
    }
    const auto easting = numberValue(argAt(*operation, 2));
    const auto northing = numberValue(argAt(*operation, 3));
    const auto height = numberValue(argAt(*operation, 4));
    const auto directionX = numberValue(argAt(*operation, 5));
    const auto directionY = numberValue(argAt(*operation, 6));
    const auto scale = numberValue(argAt(*operation, 7)).value_or(1.0);
    const double axisX = directionX.value_or(1.0);
    const double axisY = directionY.value_or(0.0);
    const double axisLength = std::hypot(axisX, axisY);
    if (!crsName || crsName->empty() || !wcs || !projectUnit || !mapUnit ||
        !easting || !northing || !height || !std::isfinite(*easting) ||
        !std::isfinite(*northing) || !std::isfinite(*height) ||
        directionX.has_value() != directionY.has_value() ||
        !std::isfinite(axisLength) || axisLength <= 0.0 ||
        !std::isfinite(scale) || scale <= 0.0) {
      revision_->coordinateDiagnostic = "The IFC projected CRS has incomplete coordinate or unit metadata.";
      return;
    }

    // Compare physical metres. This IFC operation must account for the
    // difference between project and map length units without deforming solids.
    const double metricScale = scale * *mapUnit / *projectUnit;
    if (!std::isfinite(metricScale) || std::abs(metricScale - 1.0) > 1e-8) {
      revision_->coordinateDiagnostic = "The IFC map conversion scales physical geometry beyond its declared unit conversion.";
      return;
    }

    glm::dmat4 mapFromWcs(1.0);
    mapFromWcs[0] = {axisX / axisLength, axisY / axisLength, 0.0, 0.0};
    mapFromWcs[1] = {-axisY / axisLength, axisX / axisLength, 0.0, 0.0};
    mapFromWcs[3] = glm::dvec4(*mapUnit * glm::dvec3(*easting, *northing, *height), 1.0);
    glm::dmat4 wcsInMetres = *wcs;
    wcsInMetres[3] = glm::dvec4(*projectUnit * glm::dvec3((*wcs)[3]), 1.0);
    const glm::dmat4 rendererAxes(container::geometry::zUpForwardYToRendererAxes());
    revision_->commonFromProjectMeters =
        rendererAxes * mapFromWcs * glm::inverse(wcsInMetres) * glm::transpose(rendererAxes);
    revision_->coordinateReference = upperAscii(*crsName);
    // Datum labels distinguish local vertical references with the same plan CRS.
    constexpr std::array datumFields{"Geodetic datum", "Vertical datum", "Projection", "Zone"};
    for (size_t index = 0; index < datumFields.size(); ++index) {
      if (const auto label = stringValue(argAt(*target, index + 2)); label && !label->empty())
        revision_->coordinateReference += std::string(" | ") + datumFields[index] + " " + upperAscii(*label);
    }

    // IfcMapConversion relates parallel up axes. Keep the full authored
    // matrix for revision evidence, but do not infer site plan placement from
    // a tilted or upside-down engineering frame.
    const auto& map = revision_->commonFromProjectMeters;
    const auto origin = glm::dvec3(map[3]);
    const double upError = glm::length(glm::dvec3(map[1]) - glm::dvec3(0.0, 1.0, 0.0));
    if (!std::isfinite(upError) || upError > 1e-8 || !std::isfinite(origin.x) ||
        !std::isfinite(origin.y) || !std::isfinite(origin.z)) {
      revision_->coordinateDiagnostic = "The IFC map conversion does not provide a finite level engineering frame.";
      return;
    }
    revision_->horizontalReference = util::NormalizeSiteReference(*crsName);
    revision_->verticalReference = util::NormalizeSiteReference(stringValue(argAt(*target, 3)).value_or(""));
    revision_->mapMetresPerUnit = mapUnit;
    if (revision_->horizontalReference.empty())
      revision_->coordinateDiagnostic = "The IFC map conversion lacks a supported horizontal CRS identifier.";
  }

  glm::mat4 importUnitTransform() const {
    return container::geometry::zUpForwardYToRendererAxes() *
           glm::scale(glm::mat4(1.0f), glm::vec3(importScale_ * unitScale_));
  }

  static glm::mat4 basisTransform(const glm::vec3 &location,
                                  const glm::vec3 &xAxisHint,
                                  const glm::vec3 &zAxisHint) {
    glm::vec3 zAxis = zAxisHint;
    if (glm::dot(zAxis, zAxis) <= 1.0e-12f) {
      zAxis = {0.0f, 0.0f, 1.0f};
    }
    zAxis = glm::normalize(zAxis);

    glm::vec3 xAxis = xAxisHint;
    if (glm::dot(xAxis, xAxis) <= 1.0e-12f ||
        std::abs(glm::dot(glm::normalize(xAxis), zAxis)) > 0.999f) {
      xAxis = std::abs(zAxis.x) < 0.9f ? glm::vec3(1.0f, 0.0f, 0.0f)
                                       : glm::vec3(0.0f, 1.0f, 0.0f);
    }
    xAxis = glm::normalize(xAxis - zAxis * glm::dot(zAxis, xAxis));
    glm::vec3 yAxis = glm::normalize(glm::cross(zAxis, xAxis));
    xAxis = glm::normalize(glm::cross(yAxis, zAxis));

    glm::mat4 result(1.0f);
    result[0] = glm::vec4(xAxis, 0.0f);
    result[1] = glm::vec4(yAxis, 0.0f);
    result[2] = glm::vec4(zAxis, 0.0f);
    result[3] = glm::vec4(location, 1.0f);
    return result;
  }

  glm::mat4 axis2Placement3D(uint32_t ref) const {
    if (const auto cached = axisPlacementCache_.find(ref);
        cached != axisPlacementCache_.end()) {
      return cached->second;
    }

    const Entity *placement = entity(ref);
    if (placement == nullptr || placement->type != "IFCAXIS2PLACEMENT3D") {
      return glm::mat4(1.0f);
    }

    glm::vec3 location(0.0f);
    if (const auto pointRef = firstRef(*placement, 0); pointRef.has_value()) {
      location = readPoint(*pointRef, glm::vec3(0.0f));
    }
    glm::vec3 zAxis(0.0f, 0.0f, 1.0f);
    if (const auto directionRef = firstRef(*placement, 1);
        directionRef.has_value()) {
      zAxis = readDirection(*directionRef, {0.0f, 0.0f, 1.0f});
    }
    glm::vec3 xAxis(1.0f, 0.0f, 0.0f);
    if (const auto directionRef = firstRef(*placement, 2);
        directionRef.has_value()) {
      xAxis = readDirection(*directionRef, {1.0f, 0.0f, 0.0f});
    }
    const glm::mat4 result = basisTransform(location, xAxis, zAxis);
    axisPlacementCache_[ref] = result;
    return result;
  }

  std::optional<glm::mat4> localPlacement(uint32_t ref) const {
    std::vector<const Entity *> chain;
    std::unordered_set<uint32_t> visiting;
    glm::mat4 result(1.0f);
    bool cyclic = false;
    while (true) {
      if (const auto cached = localPlacementCache_.find(ref);
          cached != localPlacementCache_.end()) {
        result = cached->second;
        break;
      }
      const Entity *placement = entity(ref);
      if (placement && placement->type == "IFCLINEARPLACEMENT") {
        // Resolve the complete parent chain in double precision before
        // converting the shared semantic frame to a drawable transform.
        const auto linear = semanticLocalPlacement(ref);
        if (!linear)
          return std::nullopt;
        result = glm::mat4(*linear);
        break;
      }
      if (placement == nullptr || placement->type != "IFCLOCALPLACEMENT")
        break;
      if (!visiting.insert(ref).second) {
        cyclic = true;
        break;
      }
      chain.push_back(placement);
      const auto parent = firstRef(*placement, 0);
      if (!parent)
        break;
      ref = *parent;
    }

    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      const Entity &placement = **it;
      if (const auto relative = firstRef(placement, 1))
        result *= axis2Placement3D(*relative);
      // A cycle has no canonical root, so its fallback is specific to this walk.
      if (!cyclic)
        localPlacementCache_.emplace(placement.id, result);
    }
    return result;
  }

  std::optional<glm::dvec3> semanticCoordinates(uint32_t ref,
      std::string_view type, size_t dimensions) const {
    const auto *value = entity(ref);
    if (!value || value->type != type)
      return std::nullopt;
    const auto coordinates = asList(argAt(*value, 0));
    if (coordinates.size() != dimensions)
      return std::nullopt;
    glm::dvec3 result(0.0);
    for (size_t axis = 0; axis < dimensions; ++axis) {
      const auto number = numberValue(&coordinates[axis]);
      if (!number || !std::isfinite(*number))
        return std::nullopt;
      result[static_cast<glm::length_t>(axis)] = *number;
    }
    return result;
  }

  std::optional<glm::dvec3> semanticDirection(const StepValue *value,
      size_t dimensions, glm::dvec3 fallback) const {
    if (!value || value->kind == StepValue::Kind::Omitted)
      return fallback;
    const auto ref = refValue(value);
    if (!ref)
      return std::nullopt;
    const auto coordinates = semanticCoordinates(*ref, "IFCDIRECTION", dimensions);
    if (!coordinates)
      return std::nullopt;
    const double length = std::hypot(coordinates->x, coordinates->y, coordinates->z);
    if (!std::isfinite(length) || length == 0.0)
      return std::nullopt;
    return *coordinates / length;
  }

  std::optional<glm::dmat4> semanticAxisPlacement(uint32_t ref) const {
    const auto *placement = entity(ref);
    if (!placement || (placement->type != "IFCAXIS2PLACEMENT2D" &&
                       placement->type != "IFCAXIS2PLACEMENT3D"))
      return std::nullopt;
    const bool is2D = placement->type == "IFCAXIS2PLACEMENT2D";
    const size_t dimensions = is2D ? 2u : 3u;
    const auto locationRef = firstRef(*placement, 0);
    if (!locationRef)
      return std::nullopt;
    const auto location = semanticCoordinates(*locationRef, "IFCCARTESIANPOINT", dimensions);
    const auto z = semanticDirection(is2D ? nullptr : argAt(*placement, 1),
                                     3u, {0.0, 0.0, 1.0});
    if (!location || !z)
      return std::nullopt;
    const glm::dvec3 defaultX = std::abs(z->x) < 0.9
        ? glm::dvec3(1.0, 0.0, 0.0) : glm::dvec3(0.0, 1.0, 0.0);
    const auto xHint = semanticDirection(argAt(*placement, is2D ? 1 : 2),
                                         dimensions, defaultX);
    if (!xHint)
      return std::nullopt;
    const glm::dvec3 y = glm::cross(*z, *xHint);
    const double length = glm::length(y);
    if (length <= 1e-12)
      return std::nullopt;
    const glm::dvec3 normalizedY = y / length;
    return glm::dmat4(glm::dvec4(glm::cross(normalizedY, *z), 0.0),
                      glm::dvec4(normalizedY, 0.0), glm::dvec4(*z, 0.0),
                      glm::dvec4(*location, 1.0));
  }

  static bool finiteSemanticTranslation(const glm::dmat4 &transform) {
    return std::isfinite(transform[3].x) && std::isfinite(transform[3].y) &&
           std::isfinite(transform[3].z);
  }

  std::optional<glm::dmat4> relativePlacement(const Entity &placement) const {
    const auto relative = firstRef(placement, 1);
    if (placement.type == "IFCLOCALPLACEMENT")
      return relative ? semanticAxisPlacement(*relative) : std::nullopt;
    if (placement.type != "IFCLINEARPLACEMENT")
      return std::nullopt;
    if (const auto frame = detail::readIfcLinearPlacement(
            entities_, placement.id, unitScale_, projectPlaneAngleScale(), stop_))
      return glm::dmat4(glm::dvec4(frame->x, 0), glm::dvec4(frame->y, 0),
                        glm::dvec4(frame->z, 0), glm::dvec4(frame->origin, 1));
    // CartesianPosition is the last field in the IFC4.1 and IFC4.3 layouts.
    const auto count = placement.args.list.size();
    const auto fallback = count >= 3 && count <= 5 ? firstRef(placement, count - 1)
                                                   : std::nullopt;
    return fallback ? semanticAxisPlacement(*fallback) : std::nullopt;
  }

  std::optional<glm::dmat4> semanticLocalPlacement(uint32_t ref) const {
    const uint32_t originalRef = ref;
    std::vector<std::pair<uint32_t, glm::dmat4>> chain;
    std::unordered_set<uint32_t> visiting;
    std::optional<glm::dmat4> result;
    while (visiting.insert(ref).second) {
      checkCancellation();
      if (const auto cached = semanticPlacementCache_.find(ref);
          cached != semanticPlacementCache_.end()) {
        result = cached->second;
        break;
      }
      const auto *placement = entity(ref);
      if (!placement)
        break;
      const auto transform = relativePlacement(*placement);
      if (!transform)
        break;
      chain.emplace_back(ref, *transform);
      // IFC4.1 starts with PlacementMeasuredAlong, without PlacementRelTo.
      const auto *parent = placement->type == "IFCLINEARPLACEMENT" &&
                           placement->args.list.size() == 4 ? nullptr : argAt(*placement, 0);
      if (!parent || parent->kind == StepValue::Kind::Omitted) {
        result = glm::dmat4(1.0);
        break;
      }
      if (parent->kind != StepValue::Kind::Ref)
        break;
      ref = parent->ref;
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      checkCancellation();
      if (result) {
        *result *= it->second;
        if (!finiteSemanticTranslation(*result))
          result.reset();
      }
      semanticPlacementCache_.try_emplace(it->first, result);
    }
    semanticPlacementCache_.try_emplace(originalRef, result);
    return result;
  }

  glm::mat4 cartesianTransformationOperator3D(uint32_t ref) const {
    const Entity *op = entity(ref);
    if (op == nullptr ||
        (op->type != "IFCCARTESIANTRANSFORMATIONOPERATOR3D" &&
         op->type != "IFCCARTESIANTRANSFORMATIONOPERATOR3DNONUNIFORM")) {
      return glm::mat4(1.0f);
    }

    glm::vec3 xAxis(1.0f, 0.0f, 0.0f);
    if (const auto directionRef = firstRef(*op, 0); directionRef.has_value()) {
      xAxis = readDirection(*directionRef, {1.0f, 0.0f, 0.0f});
    }
    glm::vec3 yAxis(0.0f, 1.0f, 0.0f);
    if (const auto directionRef = firstRef(*op, 1); directionRef.has_value()) {
      yAxis = readDirection(*directionRef, {0.0f, 1.0f, 0.0f});
    }
    glm::vec3 origin(0.0f);
    if (const auto pointRef = firstRef(*op, 2); pointRef.has_value()) {
      origin = readPoint(*pointRef, glm::vec3(0.0f));
    }
    const float scale1 =
        static_cast<float>(numberValue(argAt(*op, 3)).value_or(1.0));
    glm::vec3 zHint = glm::cross(xAxis, yAxis);
    if (glm::dot(zHint, zHint) <= 1.0e-12f) {
      zHint = {0.0f, 0.0f, 1.0f};
    }
    glm::vec3 zAxis = glm::normalize(zHint);
    if (const auto directionRef = firstRef(*op, 4); directionRef.has_value()) {
      zAxis = readDirection(*directionRef, zHint);
    }
    const float scale2 =
        op->type == "IFCCARTESIANTRANSFORMATIONOPERATOR3DNONUNIFORM"
            ? static_cast<float>(numberValue(argAt(*op, 5)).value_or(scale1))
            : scale1;
    const float scale3 =
        op->type == "IFCCARTESIANTRANSFORMATIONOPERATOR3DNONUNIFORM"
            ? static_cast<float>(numberValue(argAt(*op, 6)).value_or(scale1))
            : scale1;

    glm::mat4 result(1.0f);
    result[0] = glm::vec4(glm::normalize(xAxis) * scale1, 0.0f);
    result[1] = glm::vec4(glm::normalize(yAxis) * scale2, 0.0f);
    result[2] = glm::vec4(glm::normalize(zAxis) * scale3, 0.0f);
    result[3] = glm::vec4(origin, 1.0f);
    return result;
  }

  struct StyleWalk {
    ReferenceWalkBudget budget;
    std::unordered_map<uint32_t, size_t> visitedDepth;
    size_t incompleteBranches{};
  };

  std::optional<glm::vec4> colorFromRef(uint32_t ref, size_t depth,
                                       StyleWalk &walk) {
    if (!walk.budget.visit(depth)) {
      ++walk.incompleteBranches;
      return std::nullopt;
    }
    if (const auto cached = styleColorByReference_.find(ref);
        cached != styleColorByReference_.end()) {
      return cached->second;
    }
    const auto [visited, firstVisit] = walk.visitedDepth.try_emplace(ref, depth);
    if (!firstVisit && visited->second <= depth) {
      ++walk.incompleteBranches;
      return std::nullopt;
    }
    // A shallower route can still resolve a branch cut by the depth limit.
    visited->second = depth;

    const size_t previousIncomplete = walk.incompleteBranches;
    const auto color = readStyleColor(ref, depth, walk);
    // A cycle or a limit can change which fallback color wins from another root.
    if (walk.incompleteBranches == previousIncomplete) {
      styleColorByReference_.emplace(ref, color);
    }
    return color;
  }

  std::optional<glm::vec4> readStyleColor(uint32_t ref, size_t depth,
                                        StyleWalk &walk) {
    const Entity *colorEntity = entity(ref);
    if (colorEntity == nullptr) {
      return std::nullopt;
    }

    if (colorEntity->type == "IFCCOLOURRGB") {
      const auto r = numberValue(argAt(*colorEntity, 1));
      const auto g = numberValue(argAt(*colorEntity, 2));
      const auto b = numberValue(argAt(*colorEntity, 3));
      if (r.has_value() && g.has_value() && b.has_value()) {
        return sanitizeColor({static_cast<float>(*r), static_cast<float>(*g),
                              static_cast<float>(*b), 1.0f});
      }
      return std::nullopt;
    }

    if (colorEntity->type == "IFCSURFACESTYLERENDERING" ||
        colorEntity->type == "IFCSURFACESTYLESHADING") {
      const auto baseColorRef = firstRef(*colorEntity, 0);
      if (!baseColorRef.has_value()) {
        return std::nullopt;
      }
      auto color = colorFromRef(*baseColorRef, depth + 1, walk);
      if (!color.has_value()) {
        return std::nullopt;
      }
      const float transparency =
          static_cast<float>(numberValue(argAt(*colorEntity, 1)).value_or(0.0));
      color->a = std::clamp(1.0f - transparency, 0.0f, 1.0f);
      return sanitizeColor(*color);
    }

    if (colorEntity->type == "IFCCURVESTYLE") {
      if (const auto colorRef = firstRef(*colorEntity, 3))
        return colorFromRef(*colorRef, depth + 1, walk);
      return std::nullopt;
    }

    if (colorEntity->type == "IFCSURFACESTYLE") {
      return firstStyleColor(argAt(*colorEntity, 2), depth + 1, walk);
    }
    if (colorEntity->type == "IFCPRESENTATIONSTYLEASSIGNMENT") {
      return firstStyleColor(argAt(*colorEntity, 0), depth + 1, walk);
    }
    return std::nullopt;
  }

  std::optional<glm::vec4> firstStyleColor(const StepValue *styles,
                                          size_t depth, StyleWalk &walk) {
    for (const auto &style : asList(styles)) {
      if (walk.budget.remaining == 0) {
        ++walk.incompleteBranches;
        break;
      }
      if (style.kind != StepValue::Kind::Ref) continue;
      if (auto color = colorFromRef(style.ref, depth, walk)) return color;
    }
    return std::nullopt;
  }

  uint32_t firstCurveStroke(const StepValue *styles, size_t depth,
                            StyleWalk &walk, uint32_t &firstStyle) {
    for (const auto &value : asList(styles)) {
      if (!walk.budget.visit(depth))
        break;
      const auto id = refValue(&value);
      const auto *style = id ? entity(*id) : nullptr;
      if (!style)
        continue;
      const auto [seen, inserted] = walk.visitedDepth.try_emplace(*id, depth);
      if (!inserted && seen->second <= depth)
        continue;
      seen->second = depth;
      if (style->type == "IFCCURVESTYLE") {
        const auto [entry, fresh] = curveStrokesByStyle_.try_emplace(*id);
        if (fresh)
          entry->second = detail::readIfcCurveStroke(entities_, *style, unitScale_);
        if (!firstStyle)
          firstStyle = *id;
        if (entry->second.width > 0 || !entry->second.pattern.empty())
          return *id;
      } else if (style->type == "IFCPRESENTATIONSTYLEASSIGNMENT") {
        if (const auto stroke = firstCurveStroke(
                argAt(*style, 0), depth + 1, walk, firstStyle))
          return stroke;
      }
    }
    return 0;
  }

  std::vector<glm::vec4> colorList(uint32_t ref) const {
    const Entity *list = entity(ref);
    if (list == nullptr || list->type != "IFCCOLOURRGBLIST") {
      return {};
    }
    std::vector<glm::vec4> colors;
    for (const StepValue &tuple : asList(argAt(*list, 0))) {
      const auto values = readNumberList(&tuple);
      if (values.size() < 3u) {
        continue;
      }
      colors.push_back(sanitizeColor({static_cast<float>(values[0]),
                                      static_cast<float>(values[1]),
                                      static_cast<float>(values[2]), 1.0f}));
    }
    return colors;
  }

  void cacheStyleColors() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *source = entity(id);
      if (!source)
        continue;
      if (source->type == "IFCPRESENTATIONLAYERWITHSTYLE") {
        StyleWalk strokeWalk{};
        uint32_t curveStyle = 0;
        firstCurveStroke(argAt(*source, 7), 0, strokeWalk, curveStyle);
        if (!curveStyle)
          continue;
        StyleWalk colorWalk{};
        const CurveStyleReference layer{curveStyle,
                                        colorFromRef(curveStyle, 0, colorWalk)};
        for (const auto &assignment : asList(argAt(*source, 2))) {
          checkCancellation();
          const auto itemRef = refValue(&assignment);
          const auto *item = itemRef ? entity(*itemRef) : nullptr;
          if (!item || (!detail::isCurveEntity(item->type) &&
                        item->type != "IFCMAPPEDITEM" &&
                        item->type != "IFCGEOMETRICCURVESET" &&
                        item->type != "IFCGEOMETRICSET"))
            continue;
          const auto [entry, fresh] =
              layerCurveStyleByItem_.try_emplace(*itemRef, layer);
          // This inverse is single-valued. Avoid choosing a style based on
          // file order when layers with different styles claim the same item.
          if (!fresh && entry->second.styleId != curveStyle)
            entry->second = {};
        }
        continue;
      }
      if (source->type != "IFCSTYLEDITEM")
        continue;
      const auto itemRef = firstRef(*source, 0);
      if (!itemRef.has_value()) {
        continue;
      }
      StyleWalk walk{};
      if (auto color = firstStyleColor(argAt(*source, 1), 0, walk)) {
        styleColorByItem_[*itemRef] = *color;
      }
      StyleWalk strokeWalk{};
      uint32_t curveStyle = 0;
      const auto stroke = firstCurveStroke(argAt(*source, 1), 0, strokeWalk,
                                           curveStyle);
      if (curveStyle) {
        StyleWalk curveColorWalk{};
        auto &itemStyle = curveStyleByItem_[*itemRef];
        itemStyle.explicitStyle =
            {curveStyle, colorFromRef(curveStyle, 0, curveColorWalk)};
        if (stroke)
          itemStyle.legacyStroke = stroke;
      }
    }

    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *colorMap = entity(id);
      if (colorMap == nullptr || colorMap->type != "IFCINDEXEDCOLOURMAP") {
        continue;
      }
      const auto mappedTo = firstRef(*colorMap, 0);
      const auto colorListRef = firstRef(*colorMap, 2);
      if (!mappedTo.has_value() || !colorListRef.has_value()) {
        continue;
      }
      const auto colors = colorList(*colorListRef);
      if (colors.empty()) {
        continue;
      }

      std::vector<glm::vec4> faceColors;
      for (const StepValue &colorIndex : asList(argAt(*colorMap, 3))) {
        if (colorIndex.kind != StepValue::Kind::Number ||
            colorIndex.number < 1.0) {
          continue;
        }
        const auto index =
            static_cast<size_t>(std::lround(colorIndex.number)) - 1u;
        if (index < colors.size()) {
          faceColors.push_back(colors[index]);
        }
      }
      if (!faceColors.empty()) {
        faceColorsByFaceSet_[*mappedTo] = std::move(faceColors);
      }
    }
  }

  CurveStrokeStyles authoredCurveStroke(uint32_t styleId) const {
    const auto &stroke = curveStrokesByStyle_.at(styleId);
    return {stroke.width > 0 ? styleId : 0,
            stroke.pattern.empty() ? 0 : styleId};
  }

  void applyCurvePresentation(uint32_t item,
                              CurvePresentation &presentation) const {
    if (const auto layer = layerCurveStyleByItem_.find(item);
        layer != layerCurveStyleByItem_.end() && layer->second.styleId) {
      presentation.layer = &layer->second;
      presentation.stroke = authoredCurveStroke(layer->second.styleId);
      presentation.color = layer->second.color ? layer->second.color
                                                : presentation.directColor;
    }
    const auto style = curveStyleByItem_.find(item);
    if (!presentation.layer) {
      if (const auto color = styleColorByItem_.find(item);
          color != styleColorByItem_.end()) {
        presentation.color = color->second;
        presentation.directColor = color->second;
      }
      if (style != curveStyleByItem_.end() && style->second.legacyStroke)
        presentation.stroke = authoredCurveStroke(style->second.legacyStroke);
      return;
    }
    if (style == curveStyleByItem_.end())
      return;

    const auto &itemStyle = style->second;
    const auto defaults = authoredCurveStroke(presentation.layer->styleId);
    const auto authored = authoredCurveStroke(itemStyle.explicitStyle.styleId);
    const auto &fields = curveStrokesByStyle_.at(itemStyle.explicitStyle.styleId);
    presentation.stroke = {
        fields.widthFromLayer ? defaults.width : authored.width,
        fields.patternFromLayer ? defaults.pattern : authored.pattern};
    if (itemStyle.explicitStyle.color)
      presentation.directColor = itemStyle.explicitStyle.color;
    const auto &color = fields.colorFromLayer ? presentation.layer->color
                                               : itemStyle.explicitStyle.color;
    presentation.color = color ? color : presentation.directColor;
  }

  static bool isOpening(const Entity &product) {
    return product.type == "IFCOPENINGELEMENT" || product.type == "IFCOPENINGSTANDARDCASE";
  }

  void cacheVoidRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr || relation->type != "IFCRELVOIDSELEMENT") {
        continue;
      }

      const auto hostRef = firstRef(*relation, 4);
      const auto openingRef = firstRef(*relation, 5);
      if (!hostRef.has_value() || !openingRef.has_value()) {
        continue;
      }
      // Reference geometry describes an opening already cut into the host.
      // Keep its relationships and navigation bounds, but never subtract it
      // again or require an already-cut surface model to be a closed solid.
      const auto *opening = entity(*openingRef);
      if (!opening || !openingAperture(*opening).referenceOnly)
        openingsByHostProduct_[*hostRef].push_back(*openingRef);
      hostByOpeningProduct_[*openingRef] = *hostRef;
      appendSemanticRelationship(*hostRef, *openingRef,
                                 dotbim::SemanticRelationshipKind::Voids);
      appendRelationshipReference(*hostRef, "IFCRELVOIDSELEMENT", "Opening",
                                  *openingRef);
    }
  }

  void cacheFillRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr || relation->type != "IFCRELFILLSELEMENT") {
        continue;
      }

      const auto openingRef = firstRef(*relation, 4);
      const auto fillerRef = firstRef(*relation, 5);
      if (!openingRef.has_value() || !fillerRef.has_value()) {
        continue;
      }

      appendSemanticRelationship(*openingRef, *fillerRef,
                                 dotbim::SemanticRelationshipKind::Fills);
      appendRelationshipReference(*fillerRef, "IFCRELFILLSELEMENT", "Opening",
                                  *openingRef);
      appendRelationshipReference(*openingRef, "IFCRELFILLSELEMENT", "FilledBy",
                                  *fillerRef);
      if (const auto hostIt = hostByOpeningProduct_.find(*openingRef);
          hostIt != hostByOpeningProduct_.end()) {
        appendRelationshipReference(*fillerRef, "IFCRELFILLSELEMENT",
                                    "VoidsElement", hostIt->second);
        appendRelationshipReference(hostIt->second, "IFCRELFILLSELEMENT",
                                    "FilledBy", *fillerRef);
      }
    }
  }

  void cacheSpaceBoundaryRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const auto *relation = entity(id);
      if (!relation || (relation->type != "IFCRELSPACEBOUNDARY" &&
                        relation->type != "IFCRELSPACEBOUNDARY1STLEVEL" &&
                        relation->type != "IFCRELSPACEBOUNDARY2NDLEVEL") ||
          enumValue(argAt(*relation, 7)) != "PHYSICAL")
        continue;
      const auto spaceRef = firstRef(*relation, 4);
      const auto elementRef = firstRef(*relation, 5);
      const auto *space = spaceRef ? entity(*spaceRef) : nullptr;
      const auto *element = elementRef ? entity(*elementRef) : nullptr;
      if (space && space->type == "IFCSPACE" && element &&
          element->type != "IFCVIRTUALELEMENT")
        appendSemanticRelationship(*spaceRef, *elementRef,
                                   dotbim::SemanticRelationshipKind::SpaceBoundary);
    }
  }

  void cacheSpatialContainmentRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr ||
          relation->type != "IFCRELCONTAINEDINSPATIALSTRUCTURE") {
        continue;
      }

      const auto structureRef = firstRef(*relation, 5);
      if (!structureRef.has_value()) {
        continue;
      }
      const Entity *structure = entity(*structureRef);
      if (!structure) {
        continue;
      }

      const bool isStorey = structure->type == "IFCBUILDINGSTOREY";
      const bool isSpace = structure->type == "IFCSPACE";
      StoreyMetadata storey{};
      if (isStorey || isSpace) {
        storey.id = stringValue(argAt(*structure, 0)).value_or("");
        if (storey.id.empty())
          storey.id = fallbackRefValue(structure->id);
        storey.name = stringValue(argAt(*structure, 2)).value_or("");
      }
      for (const auto productRef : refList(argAt(*relation, 4))) {
        checkCancellation();
        appendSemanticRelationship(*structureRef, productRef,
                                   dotbim::SemanticRelationshipKind::Contains);
        if (!isStorey && !isSpace)
          continue;
        if (isStorey) {
          rememberStorey(productRef, storey);
        }
        ProductMetadata &metadata = semanticPropertiesByProduct_[productRef];
        appendProperty(
            metadata,
            makeProperty(
                "IFCRELCONTAINEDINSPATIALSTRUCTURE",
                isSpace ? "Space" : "BuildingStorey",
                storey.name.empty() ? storey.id : storey.name, "reference"));
      }
    }
  }

  void rememberStorey(uint32_t product, const StoreyMetadata &storey) {
    const auto [known, inserted] = storeyByProduct_.try_emplace(product, storey);
    if (!inserted && known->second.id != storey.id) {
      ambiguousStoreyProducts_.insert(product);
    }
  }

  struct MaterialReferenceWalk {
    ReferenceWalkBudget budget;
    std::unordered_set<uint32_t> visited;

    bool visit(uint32_t ref, size_t depth) {
      return budget.visit(depth) && visited.insert(ref).second;
    }
  };

  SemanticMaterialMetadata materialMetadata(uint32_t ref) const {
    MaterialReferenceWalk walk;
    return materialMetadata(ref, walk, 0);
  }

  SemanticMaterialMetadata materialMetadata(uint32_t ref, MaterialReferenceWalk &walk,
                                            size_t depth) const {
    if (!walk.visit(ref, depth)) {
      return {};
    }

    const Entity *source = entity(ref);
    if (source == nullptr) {
      return {};
    }

    if (source->type == "IFCMATERIAL") {
      return SemanticMaterialMetadata{
          .name = stringValue(argAt(*source, 0)).value_or(""),
          .category = stringValue(argAt(*source, 2)).value_or(""),
      };
    }

    auto fromRef = [&](size_t index) {
      if (const auto nestedRef = firstRef(*source, index);
          nestedRef.has_value()) {
        return materialMetadata(*nestedRef, walk, depth + 1);
      }
      return SemanticMaterialMetadata{};
    };

    if (source->type == "IFCMATERIALLAYER") {
      SemanticMaterialMetadata material = fromRef(0);
      if (material.name.empty()) {
        material.name = stringValue(argAt(*source, 3)).value_or("");
      }
      if (material.category.empty()) {
        material.category = stringValue(argAt(*source, 5)).value_or("");
      }
      return material;
    }

    if (source->type == "IFCMATERIALLAYERSET") {
      for (const auto layerRef : refList(argAt(*source, 0))) {
        SemanticMaterialMetadata material =
            materialMetadata(layerRef, walk, depth + 1);
        if (!material.empty()) {
          if (material.category.empty()) {
            material.category = stringValue(argAt(*source, 1)).value_or("");
          }
          return material;
        }
      }
      return SemanticMaterialMetadata{
          .name = stringValue(argAt(*source, 1)).value_or(""),
      };
    }

    if (source->type == "IFCMATERIALLAYERSETUSAGE") {
      return fromRef(0);
    }

    if (source->type == "IFCMATERIALPROFILE") {
      SemanticMaterialMetadata material = fromRef(2);
      if (material.name.empty()) {
        material.name = stringValue(argAt(*source, 0)).value_or("");
      }
      if (material.category.empty()) {
        material.category = stringValue(argAt(*source, 5)).value_or("");
      }
      return material;
    }

    if (source->type == "IFCMATERIALCONSTITUENT") {
      SemanticMaterialMetadata material = fromRef(2);
      if (material.name.empty()) {
        material.name = stringValue(argAt(*source, 0)).value_or("");
      }
      if (material.category.empty()) {
        material.category = stringValue(argAt(*source, 4)).value_or("");
      }
      return material;
    }

    if (source->type == "IFCMATERIALPROFILESET" ||
        source->type == "IFCMATERIALCONSTITUENTSET" ||
        source->type == "IFCMATERIALLIST") {
      for (size_t i = 0; i < source->args.list.size(); ++i) {
        for (const auto nestedRef : refList(argAt(*source, i))) {
          SemanticMaterialMetadata material =
              materialMetadata(nestedRef, walk, depth + 1);
          if (!material.empty()) {
            return material;
          }
        }
        SemanticMaterialMetadata material = fromRef(i);
        if (!material.empty()) {
          return material;
        }
      }
    }

    return {};
  }

  void cacheMaterialRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr || relation->type != "IFCRELASSOCIATESMATERIAL") {
        continue;
      }

      const auto materialRef = firstRef(*relation, 5);
      if (!materialRef.has_value()) {
        continue;
      }
      const SemanticMaterialMetadata material = materialMetadata(*materialRef);
      ProductMetadata materialProperties =
          materialBrowsingMetadata(*materialRef);
      const std::string materialValue =
          material.name.empty() ? materialLabel(*materialRef) : material.name;
      appendProperty(materialProperties,
                     makeProperty("IFCRELASSOCIATESMATERIAL", "Material",
                                  materialValue, "relationship"));
      appendProperty(materialProperties,
                     makeProperty("IFCRELASSOCIATESMATERIAL", "MaterialId",
                                  fallbackRefValue(*materialRef),
                                  "relationship"));
      for (const auto productRef : refList(argAt(*relation, 4))) {
        if (!material.empty()) {
          materialByProduct_[productRef] = material;
        }
        ProductMetadata &target = semanticPropertiesByProduct_[productRef];
        mergeSemanticProperties(target, materialProperties);
      }
    }
  }

  static void
  appendProperty(ProductMetadata &metadata,
                 container::geometry::dotbim::ElementProperty property) {
    if (property.name.empty() || property.value.empty()) {
      return;
    }

    const auto duplicate = std::ranges::find_if(
        metadata.properties,
        [&](const container::geometry::dotbim::ElementProperty &existing) {
          return existing.set == property.set &&
                 existing.name == property.name &&
                 existing.category == property.category;
        });
    if (duplicate == metadata.properties.end()) {
      metadata.properties.push_back(std::move(property));
    }
  }

  static std::string joinedScalarValues(const StepValue *value) {
    if (value == nullptr) {
      return {};
    }
    if (value->kind != StepValue::Kind::List) {
      return scalarLabelValue(value).value_or("");
    }

    std::string result;
    for (const StepValue &item : value->list) {
      const std::string itemValue = joinedScalarValues(&item);
      if (itemValue.empty()) {
        continue;
      }
      if (!result.empty()) {
        result += ", ";
      }
      result += itemValue;
    }
    return result;
  }

  static container::geometry::dotbim::ElementProperty
  makeProperty(std::string set, std::string name, std::string value,
               std::string category) {
    container::geometry::dotbim::ElementProperty property{};
    property.set = std::move(set);
    property.name = std::move(name);
    property.value = std::move(value);
    property.category = std::move(category);
    return property;
  }

  static std::string fallbackRefValue(uint32_t ref) {
    return "#" + std::to_string(ref);
  }

  void appendSemanticRelationship(uint32_t from, uint32_t to,
                                  dotbim::SemanticRelationshipKind kind) {
    if (!entity(from) || !entity(to))
      return;
    semanticRelationshipProducts_.insert(from);
    semanticRelationshipProducts_.insert(to);
    model_.semanticRelationships.push_back({fallbackRefValue(from), fallbackRefValue(to), kind});
  }

  std::string entityNameOrId(uint32_t ref) const {
    const Entity *source = entity(ref);
    if (source == nullptr) {
      return fallbackRefValue(ref);
    }
    std::string value = stringValue(argAt(*source, 2)).value_or("");
    if (value.empty()) {
      value = stringValue(argAt(*source, 0)).value_or("");
    }
    return value.empty() ? fallbackRefValue(ref) : value;
  }

  void appendRelationshipReference(ProductMetadata &metadata,
                                   std::string_view set, std::string name,
                                   uint32_t relatedRef) const {
    appendProperty(metadata,
                   makeProperty(std::string(set), name,
                                entityNameOrId(relatedRef), "relationship"));
    appendProperty(metadata,
                   makeProperty(std::string(set), name + "Id",
                                fallbackRefValue(relatedRef), "relationship"));
  }

  void appendRelationshipReference(uint32_t productRef, std::string_view set,
                                   std::string name, uint32_t relatedRef) {
    appendRelationshipReference(semanticPropertiesByProduct_[productRef], set,
                                std::move(name), relatedRef);
  }

  static void appendMaterialProperty(ProductMetadata &metadata, std::string set,
                                     std::string name, std::string value) {
    appendProperty(metadata, makeProperty(std::move(set), std::move(name),
                                          std::move(value), "material"));
  }

  static std::vector<uint32_t> refsAt(const Entity &source, size_t index) {
    std::vector<uint32_t> refs = refList(argAt(source, index));
    if (refs.empty()) {
      if (const auto ref = refValue(argAt(source, index)); ref.has_value()) {
        refs.push_back(*ref);
      }
    }
    return refs;
  }

  std::string materialLabel(uint32_t ref) const {
    const Entity *source = entity(ref);
    if (source == nullptr) {
      return fallbackRefValue(ref);
    }

    if (source->type == "IFCMATERIAL") {
      return stringValue(argAt(*source, 0)).value_or(fallbackRefValue(ref));
    }
    if (source->type == "IFCMATERIALLAYER") {
      std::string value = stringValue(argAt(*source, 3)).value_or("");
      if (!value.empty()) {
        return value;
      }
    }
    if (source->type == "IFCMATERIALLAYERSET") {
      return stringValue(argAt(*source, 1)).value_or(fallbackRefValue(ref));
    }
    if (source->type == "IFCMATERIALLAYERSETUSAGE") {
      if (const auto setRef = firstRef(*source, 0); setRef.has_value()) {
        return materialLabel(*setRef);
      }
    }
    if (source->type == "IFCMATERIALPROFILE" ||
        source->type == "IFCMATERIALCONSTITUENT") {
      std::string value = stringValue(argAt(*source, 0)).value_or("");
      if (!value.empty()) {
        return value;
      }
    }
    if (source->type == "IFCMATERIALPROFILESET" ||
        source->type == "IFCMATERIALCONSTITUENTSET") {
      return stringValue(argAt(*source, 0)).value_or(fallbackRefValue(ref));
    }
    if (source->type == "IFCMATERIALPROFILESETUSAGE") {
      if (const auto setRef = firstRef(*source, 0); setRef.has_value()) {
        return materialLabel(*setRef);
      }
    }

    const SemanticMaterialMetadata material = materialMetadata(ref);
    if (!material.name.empty()) {
      return material.name;
    }
    return entityNameOrId(ref);
  }

  ProductMetadata materialBrowsingMetadata(uint32_t ref) const {
    MaterialReferenceWalk walk;
    return materialBrowsingMetadata(ref, walk, 0);
  }

  ProductMetadata materialBrowsingMetadata(uint32_t ref, MaterialReferenceWalk &walk,
                                           size_t depth) const {
    ProductMetadata metadata{};
    if (!walk.visit(ref, depth)) {
      return metadata;
    }

    const Entity *source = entity(ref);
    if (source == nullptr) {
      return metadata;
    }

    auto mergeNested = [&](uint32_t nestedRef) {
      mergeSemanticProperties(metadata,
                              materialBrowsingMetadata(nestedRef, walk, depth + 1));
    };

    if (source->type == "IFCMATERIAL") {
      appendMaterialProperty(metadata, "IFCMATERIAL", "Name",
                             stringValue(argAt(*source, 0)).value_or(""));
      appendMaterialProperty(metadata, "IFCMATERIAL", "Description",
                             stringValue(argAt(*source, 1)).value_or(""));
      appendMaterialProperty(metadata, "IFCMATERIAL", "Category",
                             stringValue(argAt(*source, 2)).value_or(""));
      return metadata;
    }

    if (source->type == "IFCMATERIALLAYER") {
      const SemanticMaterialMetadata material = materialMetadata(ref);
      appendMaterialProperty(metadata, "IFCMATERIALLAYER", "Layer",
                             materialLabel(ref));
      appendMaterialProperty(metadata, "IFCMATERIALLAYER", "Material",
                             material.name);
      appendMaterialProperty(metadata, "IFCMATERIALLAYER", "Thickness",
                             joinedScalarValues(argAt(*source, 1)));
      appendMaterialProperty(
          metadata, "IFCMATERIALLAYER", "Category",
          stringValue(argAt(*source, 5)).value_or(material.category));
      if (const auto materialRef = firstRef(*source, 0);
          materialRef.has_value()) {
        mergeNested(*materialRef);
      }
      return metadata;
    }

    if (source->type == "IFCMATERIALLAYERSET") {
      appendMaterialProperty(metadata, "IFCMATERIALLAYERSET", "LayerSet",
                             materialLabel(ref));
      size_t layerIndex = 1u;
      for (const auto layerRef : refsAt(*source, 0)) {
        const Entity *layer = entity(layerRef);
        const SemanticMaterialMetadata material = materialMetadata(layerRef);
        const std::string prefix = "Layer." + std::to_string(layerIndex);
        appendMaterialProperty(metadata, "IFCMATERIALLAYERSET", prefix,
                               material.name.empty() ? materialLabel(layerRef)
                                                     : material.name);
        if (layer != nullptr) {
          appendMaterialProperty(metadata, "IFCMATERIALLAYERSET",
                                 prefix + ".Name",
                                 stringValue(argAt(*layer, 3)).value_or(""));
          appendMaterialProperty(metadata, "IFCMATERIALLAYERSET",
                                 prefix + ".Thickness",
                                 joinedScalarValues(argAt(*layer, 1)));
          appendMaterialProperty(
              metadata, "IFCMATERIALLAYERSET", prefix + ".Category",
              stringValue(argAt(*layer, 5)).value_or(material.category));
        }
        mergeNested(layerRef);
        ++layerIndex;
      }
      return metadata;
    }

    if (source->type == "IFCMATERIALLAYERSETUSAGE") {
      if (const auto setRef = firstRef(*source, 0); setRef.has_value()) {
        appendMaterialProperty(metadata, "IFCMATERIALLAYERSETUSAGE", "LayerSet",
                               materialLabel(*setRef));
        mergeNested(*setRef);
      }
      appendMaterialProperty(metadata, "IFCMATERIALLAYERSETUSAGE",
                             "LayerSetDirection",
                             enumValue(argAt(*source, 1)).value_or(""));
      appendMaterialProperty(metadata, "IFCMATERIALLAYERSETUSAGE",
                             "DirectionSense",
                             enumValue(argAt(*source, 2)).value_or(""));
      appendMaterialProperty(metadata, "IFCMATERIALLAYERSETUSAGE",
                             "OffsetFromReferenceLine",
                             joinedScalarValues(argAt(*source, 3)));
      return metadata;
    }

    if (source->type == "IFCMATERIALPROFILE") {
      const SemanticMaterialMetadata material = materialMetadata(ref);
      appendMaterialProperty(metadata, "IFCMATERIALPROFILE", "Profile",
                             materialLabel(ref));
      appendMaterialProperty(metadata, "IFCMATERIALPROFILE", "Material",
                             material.name);
      appendMaterialProperty(
          metadata, "IFCMATERIALPROFILE", "Category",
          stringValue(argAt(*source, 5)).value_or(material.category));
      if (const auto profileRef = firstRef(*source, 3);
          profileRef.has_value()) {
        appendMaterialProperty(metadata, "IFCMATERIALPROFILE",
                               "ProfileDefinition",
                               entityNameOrId(*profileRef));
      }
      if (const auto materialRef = firstRef(*source, 2);
          materialRef.has_value()) {
        mergeNested(*materialRef);
      }
      return metadata;
    }

    if (source->type == "IFCMATERIALPROFILESET") {
      appendMaterialProperty(metadata, "IFCMATERIALPROFILESET", "ProfileSet",
                             materialLabel(ref));
      size_t profileIndex = 1u;
      for (const auto profileRef : refsAt(*source, 2)) {
        const SemanticMaterialMetadata material = materialMetadata(profileRef);
        const std::string prefix = "Profile." + std::to_string(profileIndex);
        appendMaterialProperty(metadata, "IFCMATERIALPROFILESET", prefix,
                               materialLabel(profileRef));
        appendMaterialProperty(metadata, "IFCMATERIALPROFILESET",
                               prefix + ".Material", material.name);
        mergeNested(profileRef);
        ++profileIndex;
      }
      return metadata;
    }

    if (source->type == "IFCMATERIALPROFILESETUSAGE") {
      if (const auto setRef = firstRef(*source, 0); setRef.has_value()) {
        appendMaterialProperty(metadata, "IFCMATERIALPROFILESETUSAGE",
                               "ProfileSet", materialLabel(*setRef));
        mergeNested(*setRef);
      }
      appendMaterialProperty(metadata, "IFCMATERIALPROFILESETUSAGE",
                             "CardinalPoint",
                             joinedScalarValues(argAt(*source, 1)));
      appendMaterialProperty(metadata, "IFCMATERIALPROFILESETUSAGE",
                             "ReferenceExtent",
                             joinedScalarValues(argAt(*source, 2)));
      return metadata;
    }

    if (source->type == "IFCMATERIALCONSTITUENT") {
      const SemanticMaterialMetadata material = materialMetadata(ref);
      appendMaterialProperty(metadata, "IFCMATERIALCONSTITUENT", "Constituent",
                             materialLabel(ref));
      appendMaterialProperty(metadata, "IFCMATERIALCONSTITUENT", "Material",
                             material.name);
      appendMaterialProperty(
          metadata, "IFCMATERIALCONSTITUENT", "Category",
          stringValue(argAt(*source, 4)).value_or(material.category));
      if (const auto materialRef = firstRef(*source, 2);
          materialRef.has_value()) {
        mergeNested(*materialRef);
      }
      return metadata;
    }

    if (source->type == "IFCMATERIALCONSTITUENTSET") {
      appendMaterialProperty(metadata, "IFCMATERIALCONSTITUENTSET",
                             "ConstituentSet", materialLabel(ref));
      size_t constituentIndex = 1u;
      for (const auto constituentRef : refsAt(*source, 2)) {
        const SemanticMaterialMetadata material =
            materialMetadata(constituentRef);
        const std::string prefix =
            "Constituent." + std::to_string(constituentIndex);
        appendMaterialProperty(metadata, "IFCMATERIALCONSTITUENTSET", prefix,
                               materialLabel(constituentRef));
        appendMaterialProperty(metadata, "IFCMATERIALCONSTITUENTSET",
                               prefix + ".Material", material.name);
        mergeNested(constituentRef);
        ++constituentIndex;
      }
      return metadata;
    }

    if (source->type == "IFCMATERIALLIST") {
      size_t materialIndex = 1u;
      for (const auto nestedRef : refsAt(*source, 0)) {
        appendMaterialProperty(metadata, "IFCMATERIALLIST",
                               "Material." + std::to_string(materialIndex),
                               materialLabel(nestedRef));
        mergeNested(nestedRef);
        ++materialIndex;
      }
    }
    return metadata;
  }

  static void assignSemanticProperty(ProductMetadata &metadata,
                                     std::string_view name, std::string value) {
    if (value.empty()) {
      return;
    }
    const std::string key = semanticPropertyKey(name);
    if ((key == "DISCIPLINE" || key == "IFCDISCIPLINE") &&
        metadata.discipline.empty()) {
      metadata.discipline = std::move(value);
    } else if ((key == "PHASE" || key == "PHASENAME" ||
                key == "CONSTRUCTIONPHASE") &&
               metadata.phase.empty()) {
      metadata.phase = std::move(value);
    } else if ((key == "FIRERATING" || key == "FIRERESISTANCERATING" ||
                key == "FIRECLASSIFICATION") &&
               metadata.fireRating.empty()) {
      metadata.fireRating = std::move(value);
    } else if ((key == "LOADBEARING" || key == "ISLOADBEARING") &&
               metadata.loadBearing.empty()) {
      metadata.loadBearing = std::move(value);
    } else if ((key == "STATUS" || key == "ELEMENTSTATUS") &&
               metadata.status.empty()) {
      metadata.status = std::move(value);
    }
  }

  void mergeSemanticProperties(ProductMetadata &target,
                               const ProductMetadata &source) const {
    if (target.discipline.empty()) {
      target.discipline = source.discipline;
    }
    if (target.phase.empty()) {
      target.phase = source.phase;
    }
    if (target.fireRating.empty()) {
      target.fireRating = source.fireRating;
    }
    if (target.loadBearing.empty()) {
      target.loadBearing = source.loadBearing;
    }
    if (target.status.empty()) {
      target.status = source.status;
    }
    for (const auto &property : source.properties) {
      appendProperty(target, property);
    }
  }

  ProductMetadata propertySetMetadata(uint32_t ref) const {
    ProductMetadata metadata{};
    const Entity *propertySet = entity(ref);
    if (propertySet == nullptr) {
      return metadata;
    }

    if (propertySet->type == "IFCPROPERTYSET") {
      const std::string setName =
          stringValue(argAt(*propertySet, 2)).value_or(fallbackRefValue(ref));
      for (const auto propertyRef : refList(argAt(*propertySet, 4))) {
        mergeSemanticProperties(metadata,
                                propertyMetadata(propertyRef, setName, "pset"));
      }
    } else if (propertySet->type == "IFCELEMENTQUANTITY") {
      const std::string setName =
          stringValue(argAt(*propertySet, 2)).value_or("BaseQuantities");
      ReferenceWalkBudget budget{65'536};
      for (const auto quantityRef : refList(argAt(*propertySet, 5))) {
        mergeSemanticProperties(metadata,
                                quantityMetadata(quantityRef, setName, budget, 0));
      }
    } else if (propertySet->type == "IFCCOMPLEXPROPERTY") {
      mergeSemanticProperties(metadata, propertyMetadata(ref, {}, "pset"));
    } else {
      mergeSemanticProperties(metadata, propertyMetadata(ref, {}, "pset"));
    }
    return metadata;
  }

  ProductMetadata propertyMetadata(uint32_t ref, std::string_view setName,
                                   std::string_view category) const {
    ProductMetadata metadata{};
    const Entity *property = entity(ref);
    if (property == nullptr) {
      return metadata;
    }

    if (property->type == "IFCPROPERTYSINGLEVALUE") {
      const std::string name = stringValue(argAt(*property, 0)).value_or("");
      const std::string value = joinedScalarValues(argAt(*property, 2));
      assignSemanticProperty(metadata, name, value);
      appendProperty(metadata, makeProperty(std::string(setName), name, value,
                                            std::string(category)));
    } else if (property->type == "IFCPROPERTYENUMERATEDVALUE") {
      const std::string name = stringValue(argAt(*property, 0)).value_or("");
      const std::string value = joinedScalarValues(argAt(*property, 2));
      assignSemanticProperty(metadata, name, value);
      appendProperty(metadata, makeProperty(std::string(setName), name, value,
                                            std::string(category)));
    } else if (property->type == "IFCPROPERTYLISTVALUE" ||
               property->type == "IFCPROPERTYTABLEVALUE") {
      const std::string name = stringValue(argAt(*property, 0)).value_or("");
      const std::string value = joinedScalarValues(argAt(*property, 2));
      appendProperty(metadata, makeProperty(std::string(setName), name, value,
                                            std::string(category)));
    } else if (property->type == "IFCPROPERTYREFERENCEVALUE") {
      const std::string name = stringValue(argAt(*property, 0)).value_or("");
      std::string value;
      if (const auto reference = refValue(argAt(*property, 3));
          reference.has_value()) {
        value = entityNameOrId(*reference);
      } else {
        value = joinedScalarValues(argAt(*property, 3));
      }
      appendProperty(metadata, makeProperty(std::string(setName), name, value,
                                            std::string(category)));
    } else if (property->type == "IFCPROPERTYBOUNDEDVALUE") {
      const std::string name = stringValue(argAt(*property, 0)).value_or("");
      appendProperty(metadata,
                     makeProperty(std::string(setName), name + ".UpperBound",
                                  joinedScalarValues(argAt(*property, 2)),
                                  std::string(category)));
      appendProperty(metadata,
                     makeProperty(std::string(setName), name + ".LowerBound",
                                  joinedScalarValues(argAt(*property, 3)),
                                  std::string(category)));
    } else if (property->type == "IFCCOMPLEXPROPERTY") {
      const std::string complexName =
          stringValue(argAt(*property, 0)).value_or(fallbackRefValue(ref));
      std::string nestedSet = std::string(setName);
      if (nestedSet.empty()) {
        nestedSet = complexName;
      } else if (!complexName.empty()) {
        nestedSet += "." + complexName;
      }
      for (const auto propertyRef : refList(argAt(*property, 3))) {
        mergeSemanticProperties(
            metadata, propertyMetadata(propertyRef, nestedSet, category));
      }
    }
    return metadata;
  }

  ProductMetadata quantityMetadata(uint32_t ref,
                                   std::string_view setName,
                                   ReferenceWalkBudget &budget, size_t depth) const {
    checkCancellation();
    ProductMetadata metadata{};
    const Entity *quantity = entity(ref);
    if (quantity == nullptr) {
      return metadata;
    }

    // Count every visit, but only complex containers increase nesting.
    // Malformed cycles can reach this browser path before takeoff extraction.
    const bool complex = quantity->type == "IFCPHYSICALCOMPLEXQUANTITY";
    if (!budget.visit(complex ? depth : 0))
      throw std::runtime_error("IFC quantity set exceeds traversal or nesting limits");
    if (complex) {
      const std::string complexName =
          stringValue(argAt(*quantity, 0)).value_or(fallbackRefValue(ref));
      std::string nestedSet = std::string(setName);
      if (!complexName.empty()) {
        nestedSet =
            nestedSet.empty() ? complexName : nestedSet + "." + complexName;
      }
      for (const auto quantityRef : refList(argAt(*quantity, 2))) {
        mergeSemanticProperties(metadata,
                                quantityMetadata(quantityRef, nestedSet, budget, depth + 1));
      }
      return metadata;
    }

    if (!quantity->type.starts_with("IFCQUANTITY")) {
      return metadata;
    }

    const std::string name = stringValue(argAt(*quantity, 0)).value_or("");
    const std::string value = joinedScalarValues(argAt(*quantity, 3));
    appendProperty(metadata,
                   makeProperty(std::string(setName), name, value, "quantity"));
    return metadata;
  }

  void cachePropertyRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr ||
          relation->type != "IFCRELDEFINESBYPROPERTIES") {
        continue;
      }

      const auto propertySetRef = firstRef(*relation, 5);
      if (!propertySetRef.has_value()) {
        continue;
      }
      const ProductMetadata properties = propertySetMetadata(*propertySetRef);
      for (const auto productRef : refList(argAt(*relation, 4))) {
        ProductMetadata &target = semanticPropertiesByProduct_[productRef];
        mergeSemanticProperties(target, properties);
      }
    }
  }

  std::string classificationSourceName(uint32_t ref) const {
    const Entity *source = entity(ref);
    if (source == nullptr) {
      return {};
    }
    if (source->type == "IFCCLASSIFICATIONREFERENCE") {
      if (const auto sourceRef = firstRef(*source, 3); sourceRef.has_value()) {
        const std::string nested = classificationSourceName(*sourceRef);
        if (!nested.empty()) {
          return nested;
        }
      }
      return stringValue(argAt(*source, 2)).value_or("");
    }
    if (source->type == "IFCCLASSIFICATION") {
      for (const size_t index : {3u, 0u, 1u, 4u}) {
        const std::string value =
            stringValue(argAt(*source, index)).value_or("");
        if (!value.empty()) {
          return value;
        }
      }
    }
    return {};
  }

  ProductMetadata classificationMetadata(uint32_t ref) const {
    ProductMetadata metadata{};
    const Entity *classification = entity(ref);
    if (classification == nullptr) {
      return metadata;
    }

    if (classification->type == "IFCCLASSIFICATIONREFERENCE") {
      std::string value = stringValue(argAt(*classification, 1)).value_or("");
      if (value.empty()) {
        value = stringValue(argAt(*classification, 0)).value_or("");
      }
      std::string name =
          stringValue(argAt(*classification, 2)).value_or("Classification");
      if (name.empty()) {
        name = "Classification";
      }
      std::string set = classificationSourceName(ref);
      if (set.empty()) {
        set = "Classification";
      }
      appendProperty(metadata,
                     makeProperty(std::move(set), std::move(name),
                                  std::move(value), "classification"));
    } else if (classification->type == "IFCCLASSIFICATION") {
      std::string value = classificationSourceName(ref);
      appendProperty(metadata,
                     makeProperty("Classification", "Classification",
                                  std::move(value), "classification"));
    }
    return metadata;
  }

  void cacheClassificationRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr ||
          relation->type != "IFCRELASSOCIATESCLASSIFICATION") {
        continue;
      }
      const auto classificationRef = firstRef(*relation, 5);
      if (!classificationRef.has_value()) {
        continue;
      }
      const ProductMetadata classification =
          classificationMetadata(*classificationRef);
      for (const auto productRef : refList(argAt(*relation, 4))) {
        ProductMetadata &target = semanticPropertiesByProduct_[productRef];
        mergeSemanticProperties(target, classification);
      }
    }
  }

  ProductMetadata groupMetadata(uint32_t ref) const {
    ProductMetadata metadata{};
    const Entity *group = entity(ref);
    if (group == nullptr) {
      return metadata;
    }

    std::string name = "Group";
    if (group->type == "IFCSYSTEM") {
      name = "System";
    } else if (group->type == "IFCZONE") {
      name = "Zone";
    } else if (group->type == "IFCSPACE") {
      name = "Space";
    }
    appendProperty(metadata, makeProperty(group->type, name,
                                          entityNameOrId(ref), "reference"));
    return metadata;
  }

  void cacheGroupRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr || relation->type != "IFCRELASSIGNSTOGROUP") {
        continue;
      }
      const auto groupRef = firstRef(*relation, 6);
      if (!groupRef.has_value()) {
        continue;
      }
      const ProductMetadata group = groupMetadata(*groupRef);
      for (const auto productRef : refList(argAt(*relation, 4))) {
        ProductMetadata &target = semanticPropertiesByProduct_[productRef];
        mergeSemanticProperties(target, group);
      }
    }
  }

  void cacheHierarchyRelations() {
    std::unordered_map<uint32_t, uint32_t> parents;
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr || (relation->type != "IFCRELAGGREGATES" &&
                                  relation->type != "IFCRELNESTS")) {
        continue;
      }

      const auto parentRef = firstRef(*relation, 4);
      if (!parentRef.has_value()) {
        continue;
      }

      const auto *parent = entity(*parentRef);
      const auto semanticKind = relation->type == "IFCRELAGGREGATES"
          ? dotbim::SemanticRelationshipKind::Aggregates
          : dotbim::SemanticRelationshipKind::Nests;
      size_t childIndex = 1u;
      for (const auto childRef : refList(argAt(*relation, 5))) {
        checkCancellation();
        appendSemanticRelationship(*parentRef, childRef, semanticKind);
        if (parent && parent->type == "IFCBUILDINGSTOREY") {
          const auto *child = entity(childRef);
          if (child && child->type == "IFCSPACE") {
            auto identity = stringValue(argAt(*parent, 0)).value_or("");
            if (identity.empty()) identity = fallbackRefValue(*parentRef);
            rememberStorey(childRef, {std::move(identity),
                                      stringValue(argAt(*parent, 2)).value_or("")});
          }
        } else if (parent) {
          auto [entry, added] = parents.try_emplace(childRef, *parentRef);
          if (!added && entry->second != *parentRef)
            entry->second = 0; // No unique assembly owns this part.
        }
        appendRelationshipReference(childRef, relation->type, "Parent",
                                    *parentRef);
        appendRelationshipReference(*parentRef, relation->type,
                                    "Child." + std::to_string(childIndex),
                                    childRef);
        ++childIndex;
      }
    }

    // IFC stair flights and landings can be contained through their stair.
    // Resolve each chain once, independent of STEP order. Removing visited
    // edges also stops cycles. A directly assigned level always takes priority.
    std::vector<uint32_t> chain;
    while (!parents.empty()) {
      checkCancellation();
      auto child = parents.begin()->first;
      chain.clear();
      while (true) {
        const auto edge = parents.find(child);
        if (edge == parents.end())
          break;
        const auto parent = edge->second;
        parents.erase(edge);
        if (!parent || storeyByProduct_.contains(child))
          break;
        chain.push_back(child);
        child = parent;
      }
      const auto storey = storeyByProduct_.find(child);
      if (storey != storeyByProduct_.end() && !ambiguousStoreyProducts_.contains(child)) {
        const auto &level = storey->second;
        for (const auto part : chain)
          storeyByProduct_.emplace(part, level);
      }
    }
  }

  ProductMetadata typeObjectMetadata(uint32_t typeRef) const {
    ProductMetadata metadata{};
    const Entity *typeObject = entity(typeRef);
    if (typeObject == nullptr) {
      return metadata;
    }

    appendProperty(metadata,
                   makeProperty("IFCRELDEFINESBYTYPE", "Type",
                                entityNameOrId(typeRef), "relationship"));
    appendProperty(metadata,
                   makeProperty("IFCRELDEFINESBYTYPE", "TypeId",
                                fallbackRefValue(typeRef), "relationship"));
    appendProperty(metadata, makeProperty("IFCRELDEFINESBYTYPE", "TypeEntity",
                                          typeObject->type, "relationship"));

    for (const size_t propertySetIndex : {5u, 6u}) {
      for (const auto propertySetRef : refsAt(*typeObject, propertySetIndex)) {
        mergeSemanticProperties(metadata, propertySetMetadata(propertySetRef));
      }
    }

    if (const auto typeSemanticIt = semanticPropertiesByProduct_.find(typeRef);
        typeSemanticIt != semanticPropertiesByProduct_.end()) {
      mergeSemanticProperties(metadata, typeSemanticIt->second);
    }
    return metadata;
  }

  void cacheTypeRelations() {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *relation = entity(id);
      if (relation == nullptr || relation->type != "IFCRELDEFINESBYTYPE") {
        continue;
      }

      const auto typeRef = firstRef(*relation, 5);
      if (!typeRef.has_value()) {
        continue;
      }

      const ProductMetadata typeMetadata = typeObjectMetadata(*typeRef);
      for (const auto productRef : refList(argAt(*relation, 4))) {
        ProductMetadata &target = semanticPropertiesByProduct_[productRef];
        mergeSemanticProperties(target, typeMetadata);
        if (!materialByProduct_.contains(productRef)) {
          if (const auto materialIt = materialByProduct_.find(*typeRef);
              materialIt != materialByProduct_.end()) {
            materialByProduct_[productRef] = materialIt->second;
          }
        }
      }
    }
  }

  ProductMetadata productMetadata(const Entity &product) const {
    ProductMetadata metadata{};
    metadata.guid = stringValue(argAt(product, 0)).value_or("");
    metadata.displayName = stringValue(argAt(product, 2)).value_or("");
    metadata.objectType = stringValue(argAt(product, 4)).value_or("");
    metadata.sourceId = "#" + std::to_string(product.id);

    if (const auto storeyIt = storeyByProduct_.find(product.id);
        storeyIt != storeyByProduct_.end()) {
      metadata.storeyId = storeyIt->second.id;
      metadata.storeyName = storeyIt->second.name;
    }
    if (const auto materialIt = materialByProduct_.find(product.id);
        materialIt != materialByProduct_.end()) {
      metadata.materialName = materialIt->second.name;
      metadata.materialCategory = materialIt->second.category;
    }
    if (const auto semanticIt = semanticPropertiesByProduct_.find(product.id);
        semanticIt != semanticPropertiesByProduct_.end()) {
      mergeSemanticProperties(metadata, semanticIt->second);
    }
    metadata.serviceRouteDiscipline = geometry::detail::serviceRouteDiscipline(product.type);
    if (product.type == "IFCFLOWSEGMENT" || product.type == "IFCFLOWFITTING") {
      // IFC2x3 can identify these generic occurrences through an assigned type.
      const auto assignment = std::ranges::find_if(metadata.properties, [](const auto &property) {
        return property.set == "IFCRELDEFINESBYTYPE" && property.name == "TypeEntity";
      });
      if (assignment != metadata.properties.end() && assignment->value.ends_with("TYPE")) {
        auto type = std::string_view(assignment->value);
        type.remove_suffix(4);
        metadata.serviceRouteDiscipline = geometry::detail::serviceRouteDiscipline(type);
      }
    }
    if (product.type == "IFCSPACE" && ambiguousStoreyProducts_.contains(product.id)) {
      appendProperty(metadata, makeProperty("Spatial containment", "Storey",
                                            "Conflicting storey references", "relationship"));
    }
    return metadata;
  }

  void applyProductMetadata(container::geometry::dotbim::Element &element,
                            const ProductMetadata &metadata) const {
    element.guid = metadata.guid;
    element.displayName = metadata.displayName;
    element.objectType = metadata.objectType;
    element.storeyName = metadata.storeyName;
    element.storeyId = metadata.storeyId;
    element.materialName = metadata.materialName;
    element.materialCategory = metadata.materialCategory;
    element.discipline = metadata.discipline;
    element.phase = metadata.phase;
    element.fireRating = metadata.fireRating;
    element.loadBearing = metadata.loadBearing;
    element.status = metadata.status;
    element.sourceId = metadata.sourceId;
    element.properties = metadata.properties;
    element.serviceRouteDiscipline = metadata.serviceRouteDiscipline;
  }

  std::unordered_map<uint32_t, double> shapePrecisions() const {
    // A mapped item can be reused by several representations. Only join
    // seams within the tightest declared precision of its owning contexts.
    std::unordered_map<uint32_t, double> shapePrecision;
    for (const auto &[id, rep] : entities_) {
      checkCancellation();
      if (rep.type != "IFCSHAPEREPRESENTATION")
        continue;
      const auto *context = entity(representationContext(rep));
      const double authored =
          context && context->type == "IFCGEOMETRICREPRESENTATIONCONTEXT"
              ? numberValue(argAt(*context, 3)).value_or(0.)
              : 0.;
      // A coarse or malformed model precision must not merge unrelated
      // details. Bound both shell and profile repairs to 0.1 mm in source units.
      const double precision = std::isfinite(authored) && authored > 0. && unitScale_ > 0.f
          ? std::min(authored, 1.e-4 / unitScale_) : 0.;
      for (const auto &item : asList(argAt(rep, 3))) {
        const auto *shape = item.kind == StepValue::Kind::Ref ? entity(item.ref) : nullptr;
        if (shape && (shape->type == "IFCFACETEDBREP" ||
                      shape->type == "IFCFACEBASEDSURFACEMODEL" ||
                      shape->type == "IFCEXTRUDEDAREASOLID" ||
                      shape->type == "IFCEXTRUDEDAREASOLIDTAPERED" ||
                      shape->type == "IFCBOOLEANCLIPPINGRESULT" ||
                      shape->type == "IFCBOOLEANRESULT")) {
          auto [entry, added] = shapePrecision.try_emplace(shape->id, precision);
          if (!added)
            entry->second = std::min(entry->second, precision);
        }
      }
    }
    return shapePrecision;
  }

  void appendTessellatedGeometry(const std::unordered_map<uint32_t, double> &shapePrecision) {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *faceSet = entity(id);
      if (faceSet == nullptr)
        continue;
      std::vector<MeshGroup> groups;
      if (faceSet->type == "IFCTRIANGULATEDFACESET" ||
          faceSet->type == "IFCTRIANGULATEDIRREGULARNETWORK") {
        groups = appendFaceSetGeometry(*faceSet);
      } else if (faceSet->type == "IFCPOLYGONALFACESET") {
        groups = appendPolygonalFaceSetGeometry(*faceSet);
      } else if (faceSet->type == "IFCFACEBASEDSURFACEMODEL") {
        const auto precision = shapePrecision.find(id);
        groups = appendFaceBasedSurfaceGeometry(
            *faceSet, recovery_ == SurfaceRecovery::Display && precision != shapePrecision.end()
                          ? precision->second : 0.);
      } else if (faceSet->type == "IFCSHELLBASEDSURFACEMODEL") {
        groups = appendBrepGeometry(*faceSet, 0.);
        if (const auto error = conversionErrors_.find(id);
            groups.empty() && error != conversionErrors_.end())
          faceBasedSurfaceErrors_[id] = error->second;
      } else if (faceSet->type == "IFCFACETEDBREP" ||
                 faceSet->type == "IFCFACETEDBREPWITHVOIDS" ||
                 faceSet->type == "IFCADVANCEDBREP" ||
                 faceSet->type == "IFCADVANCEDBREPWITHVOIDS") {
        const auto precision = shapePrecision.find(id);
        groups = appendBrepGeometry(
            *faceSet, precision == shapePrecision.end() ? 0. : precision->second);
        if (groups.empty() && faceSet->type == "IFCFACETEDBREP" &&
            recovery_ == SurfaceRecovery::Display) {
          // Invalid shells cannot cut or be cut. In a display import keep
          // only individually validated planar faces, with their styles.
          const auto shell = firstRef(*faceSet, 0);
          const auto *outer = shell ? entity(*shell) : nullptr;
          if (outer && outer->type == "IFCCLOSEDSHELL") {
            groups = appendFaceBasedSurfaceGeometry(
                *faceSet, precision == shapePrecision.end() ? 0. : precision->second);
            if (!groups.empty()) {
              auto &warning = faceBasedSurfaceErrors_[id];
              warning = conversionErrors_.at(id) +
                        ". Retained display surfaces only." +
                        (warning.empty() ? "" : " " + warning);
            }
          }
        }
      } else {
        continue;
      }
      if (!groups.empty()) {
        groupsByItem_[id] = std::move(groups);
      }
    }
  }

  // IFC face loops are planar and preserve authored outward winding. Project
  // onto their dominant plane for Earcut, then restore the 3D orientation.
  // Test planarity in the source precision. Rounding a tilted face far
  // from the origin first can make a planar IfcPolyLoop appear twisted.
  template <typename Position = glm::vec3>
  std::optional<std::vector<TriangleVertices>>
  triangulatePlanarLoops(std::vector<std::vector<Position>> loops,
                         bool allowProfileContacts = false,
                         bool *displayProjection = nullptr,
                         double maxProjectionMetres = .02) const {
    checkCancellation();
    if (loops.empty() || loops.front().size() < 3u)
      return std::nullopt;
    const glm::dvec3 origin(loops.front().front());
    double extent = 0.0;
    for (auto &loop : loops) {
      if (loop.size() > 3u && glm::length(loop.front() - loop.back()) < 1e-7f)
        loop.pop_back();
      if (loop.size() < 3u)
        return std::nullopt;
      for (const auto &p : loop) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
          return std::nullopt;
        extent = std::max(extent, glm::length(glm::dvec3(p) - origin));
      }
    }
    glm::dvec3 normal(0.0);
    const auto &outer = loops.front();
    for (size_t i = 0; i < outer.size(); ++i)
      normal += glm::cross(glm::dvec3(outer[i]) - origin,
                           glm::dvec3(outer[(i + 1u) % outer.size()]) - origin);
    if (glm::length(normal) <= std::max(1e-20, extent * extent * 1e-12))
      return std::nullopt;
    normal = glm::normalize(normal);
    const auto sourceNormal = normal;
    const glm::dvec3 renderOrigin{glm::vec3(origin)};
    if constexpr (std::is_same_v<Position, glm::dvec3>) {
      // Narrow faces can change dominant axis after rounding. Choose the
      // projection from the actual mesh without accepting a flipped face.
      normal = glm::dvec3(0.);
      for (size_t i = 0; i < outer.size(); ++i) {
        const auto a = glm::dvec3(glm::vec3(outer[i])) - renderOrigin;
        const auto b = glm::dvec3(glm::vec3(outer[(i + 1) % outer.size()])) - renderOrigin;
        normal += glm::cross(a, b);
      }
      if (!(glm::dot(normal, sourceNormal) > 0.))
        return std::nullopt;
      normal = glm::normalize(normal);
    }
    int drop = 0;
    if (std::abs(normal.y) > std::abs(normal[drop]))
      drop = 1;
    if (std::abs(normal.z) > std::abs(normal[drop]))
      drop = 2;
    const int axisA = (drop + 1) % 3, axisB = (drop + 2) % 3;
    std::vector<std::vector<std::array<double, 2>>> polygon;
    std::vector<glm::vec3> flattened;
    double expectedArea = 0.0;
    for (size_t ring = 0; ring < loops.size(); ++ring) {
      auto &projected = polygon.emplace_back();
      for (const auto &p : loops[ring]) {
        const auto delta = glm::dvec3(p) - origin;
        const double distance = std::abs(glm::dot(delta, sourceNormal));
        if (distance > std::max(1e-7, extent * 1e-5)) {
          // Road and rail strips and small fittings can twist slightly.
          // Bound display projection by both extent and a physical distance.
          // Earcut still indexes the original 3D points, including holes.
          if (!displayProjection ||
              distance > std::min(extent * .025, maxProjectionMetres / unitScale_))
            return std::nullopt;
          *displayProjection = true;
        }
        // Use the actual mesh coordinates for edge tests and Earcut.
        // Sub-float offsets on collinear edges otherwise produce sliver
        // triangles that collapse when emitted to the vertex buffer.
        const glm::vec3 vertex(p);
        if (!std::isfinite(vertex.x) || !std::isfinite(vertex.y) ||
            !std::isfinite(vertex.z))
          return std::nullopt;
        const auto relative = glm::dvec3(vertex) - renderOrigin;
        projected.push_back({relative[axisA], relative[axisB]});
        flattened.push_back(vertex);
      }
      double area = 0.0;
      for (size_t i = 0; i < projected.size(); ++i) {
        const auto &a = projected[i],
                   &b = projected[(i + 1u) % projected.size()];
        area += a[0] * b[1] - b[0] * a[1];
      }
      expectedArea += (ring == 0 ? 1.0 : -1.0) * std::abs(area) * 0.5;
    }
    if (expectedArea <= 0.0)
      return std::nullopt;
    // Faces require simple disjoint loops. Arbitrary extrusions may also
    // have isolated, exact vertex contacts if the cap passes an additional
    // directed-edge check against every authored boundary below.
    using Point = std::array<double, 2>;
    bool hasContacts = false;
    const double epsilon = std::max(1e-24, extent * extent * 1e-12);
    auto orientation = [](const Point &a, const Point &b, const Point &c) {
      return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    };
    auto onSegment = [&](const Point &a, const Point &b, const Point &p) {
      return std::abs(orientation(a, b, p)) <= epsilon &&
             (p[0] - a[0]) * (p[0] - b[0]) + (p[1] - a[1]) * (p[1] - b[1]) <=
                 epsilon;
    };
    auto intersects = [&](const Point &a, const Point &b, const Point &c,
                          const Point &d) {
      if (allowProfileContacts && (a == c || a == d || b == c || b == d)) {
        hasContacts = true;
        const auto &p = a == c || a == d ? a : b;
        const auto &q = p == a ? b : a;
        const auto &r = p == c ? d : c;
        // A shared endpoint must not hide an overlapping line segment.
        return onSegment(p, q, r) || onSegment(p, r, q);
      }
      const double abC = orientation(a, b, c), abD = orientation(a, b, d);
      const double cdA = orientation(c, d, a), cdB = orientation(c, d, b);
      if (((abC > epsilon && abD < -epsilon) ||
           (abC < -epsilon && abD > epsilon)) &&
          ((cdA > epsilon && cdB < -epsilon) ||
           (cdA < -epsilon && cdB > epsilon)))
        return true;
      return onSegment(a, b, c) || onSegment(a, b, d) || onSegment(c, d, a) ||
             onSegment(c, d, b);
    };
    auto inside = [](const Point &p, const std::vector<Point> &ring) {
      bool result = false;
      for (size_t i = 0, j = ring.size() - 1u; i < ring.size(); j = i++) {
        const auto &a = ring[i], &b = ring[j];
        if ((a[1] > p[1]) != (b[1] > p[1]) &&
            p[0] < (b[0] - a[0]) * (p[1] - a[1]) / (b[1] - a[1]) + a[0])
          result = !result;
      }
      return result;
    };
    auto ringInside = [&](const auto &ring, const auto &other) {
      // The first point of a hole can itself be the point of contact.
      for (const auto &p : ring)
        if (!allowProfileContacts || std::ranges::find(other, p) == other.end())
          return inside(p, other);
      return false;
    };
    for (size_t r = 0; r < polygon.size(); ++r) {
      const auto &ring = polygon[r];
      if (r > 0 && !ringInside(ring, polygon.front()))
        return std::nullopt;
      for (size_t s = r + 1u; s < polygon.size(); ++s)
        if (r > 0 && (ringInside(ring, polygon[s]) ||
                      ringInside(polygon[s], ring)))
          return std::nullopt;
      for (size_t i = 0; i < ring.size(); ++i) {
        const size_t nextI = (i + 1u) % ring.size();
        for (size_t s = r; s < polygon.size(); ++s) {
          const auto &other = polygon[s];
          for (size_t j = s == r ? i + 1u : 0; j < other.size(); ++j) {
            if ((j % 1024u) == 0u)
              checkCancellation();
            const size_t nextJ = (j + 1u) % other.size();
            if (s == r && (j == nextI || nextJ == i))
              continue;
            if (intersects(ring[i], ring[nextI], other[j], other[nextJ]))
              return std::nullopt;
          }
        }
      }
    }
    checkCancellation();
    const auto indices = mapbox::earcut<uint32_t>(polygon);
    checkCancellation();
    std::vector<TriangleVertices> triangles;
    std::vector<bool> used(flattened.size(), false);
    double triangulatedArea = 0.0;
    for (size_t i = 0; i + 2u < indices.size(); i += 3u) {
      std::array<glm::vec3, 3> p{flattened.at(indices[i]),
                                 flattened.at(indices[i + 1u]),
                                 flattened.at(indices[i + 2u])};
      const auto cross = glm::cross(glm::dvec3(p[1]) - glm::dvec3(p[0]),
                                    glm::dvec3(p[2]) - glm::dvec3(p[0]));
      if (glm::dot(cross, normal) < 0.0)
        std::swap(p[1], p[2]);
      if (glm::length(cross) <= 1e-20)
        continue;
      triangulatedArea += std::abs(cross[drop]) * 0.5;
      triangles.push_back({p});
      for (size_t j = 0; j < 3; ++j)
        used[indices[i + j]] = true;
    }
    // Reject incomplete triangulation instead of displaying filled holes or
    // silently losing faces. Area alone is not a general topology validator.
    if (triangles.empty() || std::abs(triangulatedArea - expectedArea) >
                                 std::max(1e-12, expectedArea * 1e-5))
      return std::nullopt;
    // Earcut may remove collinear boundary samples. Keep those samples on
    // output edges so both faces sharing a subdivided B-rep edge stay welded.
    size_t checks = 0;
    for (size_t vertex = 0; vertex < flattened.size(); ++vertex) {
      if (used[vertex])
        continue;
      const auto &p = flattened[vertex];
      const auto delta = glm::dvec3(p) - renderOrigin;
      const Point projected{delta[axisA], delta[axisB]};
      bool inserted = false;
      for (size_t i = 0; i < triangles.size() && !inserted; ++i) {
        if (++checks > 8000000)
          return std::nullopt;
        for (size_t j = 0; j < 3; ++j) {
          const auto a = triangles[i].positions[j];
          const auto b = triangles[i].positions[(j + 1) % 3];
          const auto c = triangles[i].positions[(j + 2) % 3];
          const auto da = glm::dvec3(a) - renderOrigin, db = glm::dvec3(b) - renderOrigin;
          if (hasContacts && p == a) {
            inserted = true; // Earcut used another occurrence of this point.
            break;
          }
          if (p == a || p == b ||
              !onSegment({da[axisA], da[axisB]}, {db[axisA], db[axisB]},
                         projected))
            continue;
          triangles[i] = {{a, p, c}};
          triangles.push_back({{p, b, c}});
          inserted = true;
          break;
        }
      }
      if (!inserted)
        return std::nullopt;
    }
    if constexpr (std::is_same_v<Position, glm::vec3>) {
      if (hasContacts && !matchesProfileBoundary(loops, triangles))
        return std::nullopt;
    }
    return triangles;
  }

  std::vector<MeshGroup> appendPolygonalFaceSetGeometry(const Entity &faceSet) {
    const auto pointsRef = firstRef(faceSet, 0);
    if (!pointsRef)
      return {};
    const auto points = readPointList3D(*pointsRef);
    const auto pnIndex = readPositiveIndexList(argAt(faceSet, 3));
    if (points.empty())
      return {};
    const bool hasPnIndex =
        argAt(faceSet, 3) && argAt(faceSet, 3)->kind == StepValue::Kind::List;
    if (hasPnIndex && pnIndex.size() != asList(argAt(faceSet, 3)).size())
      return {};
    // Earcut only uses the authored loop points. Recover the corresponding
    // indexed handle within this face, retaining ambiguity as an unshared
    // vertex if different handles name the same position.
    std::map<std::array<float, 3>, uint32_t> faceVertexIds;
    auto readLoop = [&](const StepValue *value) -> std::vector<glm::vec3> {
      std::vector<glm::vec3> loop;
      const auto indices = readPositiveIndexList(value);
      if (indices.size() != asList(value).size())
        return {};
      for (uint32_t index : indices) {
        if (hasPnIndex) {
          if (index == 0 || index > pnIndex.size())
            return {};
          index = pnIndex[index - 1u];
        }
        if (index == 0 || index > points.size())
          return {};
        const auto &point = points[index - 1u];
        if (!std::isfinite(point.x) || !std::isfinite(point.y) ||
            !std::isfinite(point.z))
          return {};
        loop.push_back(point);
        auto [found, inserted] = faceVertexIds.try_emplace(
            std::array{point.x, point.y, point.z}, index);
        if (!inserted && found->second != index) found->second = 0;
      }
      return loop;
    };
    std::map<uint32_t, StyledFaceGroup> groups;
    const auto colorIt = faceColorsByFaceSet_.find(faceSet.id);
    const bool display = recovery_ == SurfaceRecovery::Display;
    size_t recovered = 0, rejected = 0;
    const auto faces = refList(argAt(faceSet, 2));
    if (faces.size() != asList(argAt(faceSet, 2)).size())
      return {};
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
      const uint32_t faceRef = faces[faceIndex];
      const Entity *face = entity(faceRef);
      if (!face || (face->type != "IFCINDEXEDPOLYGONALFACE" &&
                    face->type != "IFCINDEXEDPOLYGONALFACEWITHVOIDS"))
        return {};
      faceVertexIds.clear();
      std::vector<std::vector<glm::vec3>> loops{readLoop(argAt(*face, 0))};
      if (face->type == "IFCINDEXEDPOLYGONALFACEWITHVOIDS")
        for (const auto &inner : asList(argAt(*face, 1)))
          loops.push_back(readLoop(&inner));
      bool repaired = false;
      for (auto &loop : loops) {
        // A bad reference invalidates the set. Never drop a malformed hole
        // and then triangulate its exterior as a filled polygon.
        if (loop.size() < 3u)
          return {};
        if (display) {
          const auto end = std::unique(loop.begin(), loop.end());
          repaired |= end != loop.end();
          loop.erase(end, loop.end());
        }
      }
      auto triangles = triangulatePlanarLoops(std::move(loops), false,
                                               display ? &repaired : nullptr);
      if (!triangles || !std::ranges::all_of(*triangles, validMeshTriangle)) {
        if (!display)
          return {};
        ++rejected;
        continue;
      }
      recovered += repaired;
      for (auto &triangle : *triangles) {
        for (size_t corner = 0; corner < 3; ++corner) {
          const auto &p = triangle.positions[corner];
          const auto id = faceVertexIds.find({p.x, p.y, p.z});
          if (id != faceVertexIds.end()) triangle.sourceVertexIds[corner] = id->second;
        }
      }
      const auto color = colorIt != faceColorsByFaceSet_.end() &&
                                 faceIndex < colorIt->second.size()
                             ? colorIt->second[faceIndex]
                         : styleColorByItem_.contains(faceSet.id)
                             ? styleColorByItem_.at(faceSet.id)
                             : defaultColor();
      auto &group = groups[packColor(color)];
      group.color = color;
      group.triangles.insert(group.triangles.end(), triangles->begin(),
                             triangles->end());
    }
    const bool surfaceOnly = recovered || rejected;
    if (surfaceOnly && !groups.empty())
      faceBasedSurfaceErrors_[faceSet.id] =
          "Retained display surfaces only. Recovered " + std::to_string(recovered) +
          " polygonal faces, omitted " + std::to_string(rejected) + ".";
    return appendStyledFaceGroups(groups, surfaceOnly);
  }

  std::optional<glm::dvec3> readBrepPoint(uint32_t ref) const {
    const auto *point = entity(ref);
    if (!point || point->type != "IFCCARTESIANPOINT")
      return std::nullopt;
    const auto coordinates = readNumberList(argAt(*point, 0));
    if (coordinates.size() != 3 || asList(argAt(*point, 0)).size() != 3)
      return std::nullopt;
    return glm::dvec3(coordinates[0], coordinates[1], coordinates[2]);
  }

  static void putLargestPlanarLoopFirst(std::vector<std::vector<glm::dvec3>> &loops) {
    // IfcFace.Bounds is an unordered set. Without an explicit outer bound,
    // use the largest loop and validate containment during triangulation.
    const auto areaSquared = [](const std::vector<glm::dvec3> &loop) {
      glm::dvec3 area(0);
      if (loop.empty())
        return 0.;
      const glm::dvec3 origin(loop.front());
      for (size_t i = 0; i < loop.size(); ++i)
        area += glm::cross(glm::dvec3(loop[i]) - origin,
                          glm::dvec3(loop[(i + 1) % loop.size()]) - origin);
      return glm::dot(area, area);
    };
    std::iter_swap(loops.begin(), std::ranges::max_element(loops, {}, areaSquared));
  }

  // A display-only planar face may touch itself at a vertex, double back
  // along a zero-width spur, or have a hole touching its outer boundary.
  // Use only authored points and check the projected winding and area. Never
  // rely on this tessellation to certify a solid or to subtract openings.
  std::optional<std::vector<TriangleVertices>> triangulateDisplayFace(
      const std::vector<std::vector<glm::vec3>> &loops, double precision) const {
    const glm::dvec3 origin(loops.front().front());
    glm::dvec3 normal(0.);
    double extent = 0.;
    const auto &outer = loops.front();
    for (size_t i = 0; i < outer.size(); ++i) {
      const auto a = glm::dvec3(outer[i]) - origin;
      normal += glm::cross(a, glm::dvec3(outer[(i + 1) % outer.size()]) - origin);
      extent = std::max(extent, glm::length(a));
    }
    if (!(glm::length(normal) > std::max(1e-20, extent * extent * 1e-12)))
      return std::nullopt;
    normal = glm::normalize(normal);
    const double tolerance = std::min(
        precision, (glm::length(origin) + extent) * std::numeric_limits<float>::epsilon());
    int drop = std::abs(normal.x) > std::abs(normal.y) ? 0 : 1;
    if (std::abs(normal.z) > std::abs(normal[drop]))
      drop = 2;
    int u = (drop + 1) % 3, v = (drop + 2) % 3;
    if (normal[drop] < 0)
      std::swap(u, v);
    std::vector<glm::vec3> points;
    manifold::PolygonsIdx polygon;
    double expected = 0.;
    for (const auto &loop : loops) {
      auto &ring = polygon.emplace_back();
      double area = 0.;
      for (size_t i = 0; i < loop.size(); ++i) {
        const auto p = glm::dvec3(loop[i]) - origin;
        if (!(std::abs(glm::dot(normal, p)) <= tolerance))
          return std::nullopt;
        const auto next = glm::dvec3(loop[(i + 1) % loop.size()]) - origin;
        area += p[u] * next[v] - p[v] * next[u];
        ring.push_back({{p[u], p[v]}, static_cast<int>(points.size())});
        points.push_back(loop[i]);
      }
      if (area == 0.)
        return std::nullopt;
      if ((area > 0) != (polygon.size() == 1))
        std::ranges::reverse(ring);
      expected += polygon.size() == 1 ? std::abs(area) : -std::abs(area);
    }
    if (!(expected > 0.))
      return std::nullopt;
    for (const double epsilon : {0., tolerance}) {
      checkCancellation();
      std::vector<manifold::ivec3> indices;
      try {
        indices = manifold::TriangulateIdx(polygon, epsilon);
      } catch (const std::runtime_error &) {
        continue;
      }
      std::vector<TriangleVertices> triangles;
      double area = 0.;
      for (const auto &t : indices) {
        const auto a = points.at(t.x), b = points.at(t.y), c = points.at(t.z);
        const auto ab = glm::dvec3(b) - glm::dvec3(a), ac = glm::dvec3(c) - glm::dvec3(a);
        const double twiceArea = ab[u] * ac[v] - ab[v] * ac[u];
        if (twiceArea <= 0.) {
          // A substantial reversed triangle indicates a crossing or a
          // misplaced hole. Only a sub-precision sliver can be ignored.
          if (-twiceArea > tolerance * std::max({glm::length(ab), glm::length(ac),
                                                 glm::length(ac - ab)})) {
            triangles.clear();
            break;
          }
          continue;
        }
        area += twiceArea;
        triangles.push_back({{a, b, c}});
      }
      if (!triangles.empty() && std::abs(area - expected) <= expected * 1e-5)
        return triangles;
    }
    return std::nullopt;
  }

  std::optional<std::vector<TriangleVertices>>
  readPlanarSurfaceFace(uint32_t faceRef, std::string &reason,
                        double displayPrecision, bool displaySurface = false) const {
    const auto fail = [&](std::string message) -> std::optional<std::vector<TriangleVertices>> {
      reason = "Face #" + std::to_string(faceRef) + ": " + std::move(message);
      return std::nullopt;
    };
    const auto *face = entity(faceRef);
    if (!face || face->type != "IFCFACE")
      return fail("Expected a planar IFCFACE");
    const auto bounds = refList(argAt(*face, 0));
    if (bounds.empty() || bounds.size() > 4096 ||
        bounds.size() != asList(argAt(*face, 0)).size())
      return fail("Invalid face bounds");

    std::vector<std::vector<glm::dvec3>> loops;
    bool hasOuter = false;
    size_t faceVertices = 0;
    for (const uint32_t boundRef : bounds) {
      const auto *bound = entity(boundRef);
      if (!bound || (bound->type != "IFCFACEOUTERBOUND" && bound->type != "IFCFACEBOUND"))
        return fail("Invalid boundary #" + std::to_string(boundRef));
      const bool outer = bound->type == "IFCFACEOUTERBOUND";
      if (outer && hasOuter)
        return fail("Multiple outer bounds");
      const auto orientation = enumValue(argAt(*bound, 1)).value_or("");
      if (orientation != "T" && orientation != "F")
        return fail("Invalid boundary orientation");
      const auto loopRef = firstRef(*bound, 0);
      const auto *poly = loopRef ? entity(*loopRef) : nullptr;
      if (!poly || poly->type != "IFCPOLYLOOP")
        return fail("Expected a polygon loop in boundary #" + std::to_string(boundRef));
      const auto points = refList(argAt(*poly, 0));
      if (points.size() < 3 || points.size() > 8192 - faceVertices ||
          points.size() != asList(argAt(*poly, 0)).size())
        return fail("Invalid or excessive loop entries");
      faceVertices += points.size();
      std::vector<glm::dvec3> loop;
      loop.reserve(points.size());
      for (const uint32_t pointRef : points) {
        const auto point = readBrepPoint(pointRef);
        if (!point)
          return fail("Invalid Cartesian point #" + std::to_string(pointRef));
        loop.emplace_back(*point);
      }
      if (orientation == "F")
        std::ranges::reverse(loop);
      if (outer) {
        loops.insert(loops.begin(), std::move(loop));
        hasOuter = true;
      } else {
        loops.push_back(std::move(loop));
      }
    }
    if (!hasOuter && loops.size() > 1)
      putLargestPlanarLoopFirst(loops);
    // Surface-model fittings may have slightly warped rims. Permit up to
    // 0.5 mm for triangulation only, keeping every authored 3D point.
    bool projected = false;
    auto triangles = triangulatePlanarLoops(
        displayPrecision > 0 ? loops : std::move(loops), false,
        displaySurface ? &projected : nullptr, .0005);
    if (!triangles && displayPrecision > 0) {
      std::vector<std::vector<glm::vec3>> displayLoops;
      for (const auto &loop : loops)
        displayLoops.emplace_back(loop.begin(), loop.end());
      triangles = triangulateDisplayFace(displayLoops, displayPrecision);
    }
    if (!triangles || !std::ranges::all_of(*triangles, validMeshTriangle))
      return fail("Invalid planar face loops or triangulation");
    return triangles;
  }

  struct StyledFaceGroup {
    glm::vec4 color;
    std::vector<TriangleVertices> triangles;
  };

  std::vector<MeshGroup> appendStyledFaceGroups(
      const std::map<uint32_t, StyledFaceGroup> &groups, bool surfaceOnly) {
    std::vector<MeshGroup> result;
    std::unordered_map<uint32_t, uint32_t> sourceVertexMap;
    for (const auto &[_, group] : groups) {
      if (auto mesh = appendTriangleMesh(group.triangles, group.color, std::nullopt,
                                         &sourceVertexMap)) {
        mesh->surfaceOnly = surfaceOnly;
        result.push_back(*mesh);
      }
    }
    return result;
  }

  std::vector<MeshGroup> appendFaceBasedSurfaceGeometry(
      const Entity &item, double displayPrecision = 0.) {
    const bool displaySurface = item.type == "IFCFACEBASEDSURFACEMODEL" &&
                                recovery_ == SurfaceRecovery::Display;
    const auto fail = [&](std::string reason) -> std::vector<MeshGroup> {
      faceBasedSurfaceErrors_[item.id] = std::move(reason);
      return {};
    };
    constexpr size_t faceBudget = 65536;
    const auto sets = item.type == "IFCFACETEDBREP" ? asList(&item.args).first(1)
                                                    : asList(argAt(item, 0));
    if (sets.empty() || sets.size() > faceBudget)
      return fail("Invalid or excessive connected face sets");

    const auto baseColor = styleColorByItem_.contains(item.id)
                               ? styleColorByItem_.at(item.id) : defaultColor();
    std::map<uint32_t, StyledFaceGroup> groups;
    std::unordered_set<uint32_t> seenSets;
    uint32_t nextVertexId = 1;
    size_t faceCount = 0, triangleCount = 0, rejected = 0;
    std::string firstFailure;
    const auto reject = [&](std::string reason) {
      if (rejected++ == 0)
        firstFailure = std::move(reason);
    };
    for (const auto &setValue : sets) {
      checkCancellation();
      const auto setRef = refValue(&setValue);
      if (!setRef) {
        reject("Expected a connected face set reference");
        continue;
      }
      const auto *set = entity(*setRef);
      if (!set || (set->type != "IFCCONNECTEDFACESET" && set->type != "IFCOPENSHELL" &&
                   set->type != "IFCCLOSEDSHELL") || !seenSets.insert(*setRef).second) {
        reject("Invalid or repeated connected face set #" + std::to_string(*setRef));
        continue;
      }
      const auto faces = asList(argAt(*set, 0));
      if (faces.size() > faceBudget - faceCount)
        return fail("Surface model exceeds its face budget");
      faceCount += faces.size();
      if (faces.empty()) {
        reject("Missing faces in set #" + std::to_string(*setRef));
        continue;
      }
      const auto setColor = styleColorByItem_.contains(*setRef)
                                ? styleColorByItem_.at(*setRef) : baseColor;
      std::map<std::array<float, 3>, uint32_t> vertexIds;
      std::unordered_set<uint32_t> seenFaces;
      for (const auto &faceValue : faces) {
        checkCancellation();
        const auto faceRef = refValue(&faceValue);
        if (!faceRef) {
          reject("Expected a face reference in set #" + std::to_string(*setRef));
          continue;
        }
        if (!seenFaces.insert(*faceRef).second) {
          // CfsFaces is a SET. A second reference to the same face adds
          // no surface and should never generate coincident triangles.
          if (!displaySurface)
            reject("Repeated face #" + std::to_string(*faceRef));
          continue;
        }
        std::string reason;
        auto triangles = readPlanarSurfaceFace(*faceRef, reason, displayPrecision, displaySurface);
        if (!triangles) {
          reject(std::move(reason));
          continue;
        }
        triangleCount += triangles->size();
        if (triangleCount > 1000000)
          return fail("Surface model exceeds its triangulation budget");
        assignSurfaceVertexIds(*triangles, vertexIds, nextVertexId);
        const auto color = styleColorByItem_.contains(*faceRef)
                               ? styleColorByItem_.at(*faceRef) : setColor;
        auto &group = groups[packColor(color)];
        group.color = color;
        group.triangles.insert(group.triangles.end(), triangles->begin(), triangles->end());
      }
    }
    if (rejected)
      faceBasedSurfaceErrors_[item.id] = "Skipped " + std::to_string(rejected) +
          " invalid faces or face sets. " + firstFailure;
    return appendStyledFaceGroups(groups, true);
  }

  struct BrepEdge {
    uint32_t start = 0, end = 0;
    uint32_t geometry = 0;
    bool sameSense = true;
    std::vector<glm::vec3> points;
  };

  struct BrepSeamUse {
    uint32_t edge, bound;
    bool forward, outer;
    size_t firstSample, sampleCount;
  };

  struct BrepChartUse {
    uint32_t edge;
    bool forward;
  };
  struct BrepChartBound {
    std::vector<BrepChartUse> uses;
    bool reversed = false;
  };

  using BrepEdges = std::unordered_map<uint32_t, BrepEdge>;
  using BrepChartLifts = std::vector<std::vector<glm::dvec2>>;

  struct BrepEdgeFeatures {
    std::vector<glm::dvec3> poles;
    std::vector<uint32_t> splineSurfaces;
  };
  using BrepEdgeFeatureMap = std::unordered_map<uint32_t, BrepEdgeFeatures>;
  using BrepSurfaceCharts =
      std::unordered_map<uint32_t, std::vector<detail::ParametricSurface>>;

  static bool isBrepSpline(const Entity &surface) {
    return surface.type == "IFCBSPLINESURFACEWITHKNOTS" ||
           surface.type == "IFCRATIONALBSPLINESURFACEWITHKNOTS";
  }

  static double parameterInBrepTrim(double parameter, double first,
                                     double direction, double period) {
    if (period > 0) {
      double offset = std::fmod(direction * (parameter - first), period);
      if (offset < 0)
        offset += period;
      return first + direction * offset;
    }
    return parameter;
  }

  std::optional<double> findBrepEdgeParameter(
      const ParametricCurve &curve, glm::dvec3 target,
      std::span<const CurveSample> samples, double tolerance, double chord,
      bool &searchExceeded) const {
    if (curve.inverse)
      return curveParameterAtPoint(curve, target, tolerance);
    size_t candidates = 0;
    for (size_t i = 1; i < samples.size(); ++i) {
      const auto &a = samples[i - 1], &b = samples[i];
      if (glm::length(target - a.point) <= tolerance)
        return a.parameter;
      const auto delta = b.point - a.point;
      const double squaredLength = glm::dot(delta, delta);
      const double fraction =
          squaredLength > 0
              ? std::clamp(glm::dot(target - a.point, delta) / squaredLength, 0.,
                           1.)
              : 0.;
      if (glm::length(target - (a.point + fraction * delta)) > chord + tolerance)
        continue;
      if (++candidates > 16) {
        searchExceeded = true;
        return std::nullopt;
      }
      checkCancellation();
      auto local = curve;
      local.period = 0;
      local.domain = std::minmax({a.parameter, b.parameter});
      if (const auto root = curveParameterAtPoint(local, target, tolerance))
        return root;
    }
    return std::nullopt;
  }

  void refineBrepSplineEdge(const BrepEdge &edge, const ParametricCurve &curve,
                            std::span<const uint32_t> surfaces,
                            const BrepSurfaceCharts &charts,
                            std::optional<double> angle,
                            std::vector<CurveSample> &samples) const {
    const double first = samples.front().parameter;
    const double last = samples.back().parameter;
    const double direction = edge.sameSense ? 1 : -1;
    double extent = 0;
    for (const auto &sample : samples)
      extent = std::max(extent, glm::length(sample.point - samples.front().point));
    const double tolerance = std::max(1e-7 / unitScale_, extent * 2e-7);
    const auto chord = .0005 / unitScale_;
    std::vector<CurveSample> additions;
    for (uint32_t surfaceRef : surfaces) {
      checkCancellation();
      const auto &surface = charts.at(surfaceRef).front();
      const auto references = brepPcurveReferences(edge.geometry, surfaceRef);
      if (references.empty()) {
        auto roots = detail::sampleIfcBrepSplineEdgeCreases(
            surface, curve, samples, unitScale_, stop_);
        additions.insert(additions.end(), roots.begin(), roots.end());
        continue;
      }
      const auto *geometry = entity(edge.geometry);
      if (references.size() != (geometry->type == "IFCSEAMCURVE" ? 2u : 1u))
        throw std::runtime_error("Unexpected number of pcurves on the spline face basis");
      for (uint32_t ref : references) {
        const auto uv = readBrepPcurve(ref, surfaceRef, angle);
        if (!uv)
          throw std::runtime_error("Expected a bounded 2D curve for pcurve #" +
                                   std::to_string(ref));
        const auto targets =
            detail::sampleIfcPcurveCreasePoints(*uv, surface, stop_);
        for (const auto &target : targets) {
          checkCancellation();
          bool searchExceeded = false;
          const auto root = findBrepEdgeParameter(
              curve, target, samples, tolerance, chord, searchExceeded);
          if (searchExceeded)
            throw std::runtime_error(
                "Spline edge crease search exceeds its candidate budget");
          if (!root)
            continue;
          const double parameter =
              parameterInBrepTrim(*root, first, direction, curve.period);
          if (direction * (parameter - first) <= 0 ||
              direction * (last - parameter) <= 0)
            continue;
          const auto point = curve.point(parameter);
          if (point && glm::length(*point - target) <= tolerance)
            additions.push_back({parameter, *point});
        }
      }
    }
    for (const auto &sample : additions) {
      checkCancellation();
      const auto after = std::ranges::lower_bound(
          samples, direction * sample.parameter, {},
          [direction](const CurveSample &s) { return direction * s.parameter; });
      const auto coincides = [&](const CurveSample &existing) {
        return existing.parameter == sample.parameter ||
               glm::vec3(existing.point) == glm::vec3(sample.point);
      };
      if ((after != samples.end() && coincides(*after)) ||
          (after != samples.begin() && coincides(*(after - 1))))
        continue;
      if (samples.size() >= 4097)
        throw std::runtime_error(
            "Spline crease insertion exceeds the shared edge sample budget");
      samples.insert(after, sample);
    }
  }

  std::optional<BrepEdge> readBrepEdge(uint32_t ref,
                                      const BrepEdgeFeatures &features,
                                      const BrepSurfaceCharts &charts,
                                      std::optional<double> angle,
                                      bool &explicitCurveRecovery,
                                      std::string &error) const {
    const auto *edge = entity(ref);
    if (!edge || edge->type != "IFCEDGECURVE") {
      error = "Expected IfcEdgeCurve #" + std::to_string(ref);
      return std::nullopt;
    }
    const auto start = firstRef(*edge, 0), end = firstRef(*edge, 1);
    const auto vertexPoint = [&](std::optional<uint32_t> vertexRef) {
      const auto *vertex = vertexRef ? entity(*vertexRef) : nullptr;
      const auto pointRef = vertex && vertex->type == "IFCVERTEXPOINT"
                                ? firstRef(*vertex, 0)
                                : std::nullopt;
      return pointRef ? readBrepPoint(*pointRef) : std::nullopt;
    };
    const auto a = vertexPoint(start), b = vertexPoint(end);
    auto geometry = firstRef(*edge, 2);
    const auto sense = enumValue(argAt(*edge, 3)).value_or("");
    if (!a || !b || !geometry || (sense != "T" && sense != "F")) {
      error = "Invalid vertices, geometry or SameSense on edge #" +
              std::to_string(ref);
      return std::nullopt;
    }
    // Some archived NURBS exports omit AssociatedGeometry while explicitly
    // selecting Curve3D. Use only that declared master, and still check the
    // endpoints, surface trims, winding and shell topology below.
    const auto *wrapper = entity(*geometry);
    if (recovery_ == SurfaceRecovery::Display && wrapper &&
        (wrapper->type == "IFCINTERSECTIONCURVE" || wrapper->type == "IFCSURFACECURVE") &&
        argAt(*wrapper, 1) && argAt(*wrapper, 1)->kind == StepValue::Kind::Omitted &&
        enumValue(argAt(*wrapper, 2)) == "CURVE3D") {
      if (const auto explicitCurve = firstRef(*wrapper, 0)) {
        geometry = explicitCurve;
        explicitCurveRecovery = true;
      }
    }
    auto curve = detail::readIfcEdgeCurve(entities_, *geometry, unitScale_,
                                          angle, *a, *b, error);
    if (!curve)
      return std::nullopt;
    if (curve->dimension != 3) {
      error = "B-rep edge geometry must be a three-dimensional curve";
      return std::nullopt;
    }
    const double tolerance = 1e-7 / unitScale_;
    double first, last;
    if (*start == *end && curve->domain && curve->period <= 0) {
      // The edge's shared vertex intentionally occurs twice in its bounded
      // curve domain. Verify both endpoints before attempting a unique inverse.
      const auto p = curve->point(curve->domain->first);
      const auto q = curve->point(curve->domain->second);
      if (!p || !q || glm::length(*p - *a) > tolerance ||
          glm::length(*q - *a) > tolerance) {
        error = "Closed edge does not cover a closed bounded curve";
        return std::nullopt;
      }
      first = sense == "T" ? curve->domain->first : curve->domain->second;
      last = sense == "T" ? curve->domain->second : curve->domain->first;
    } else {
      const auto startParameter = curveParameterAtPoint(*curve, *a, tolerance),
                 endParameter = curveParameterAtPoint(*curve, *b, tolerance);
      if (!startParameter || !endParameter) {
        error =
            "Edge vertices do not lie on curve #" + std::to_string(*geometry);
        return std::nullopt;
      }
      first = *startParameter;
      last = *endParameter;
      if (curve->period > 0) {
        const double direction = sense == "T" ? 1 : -1;
        double span = std::fmod(direction * (last - first), curve->period);
        if (span <= 0)
          span += curve->period;
        last = first + direction * span;
      }
    }
    if ((sense == "T" && last <= first) || (sense == "F" && last >= first)) {
      error = "Edge SameSense conflicts with its endpoint parameters";
      return std::nullopt;
    }
    // Reserve part of the face's 1 mm budget for float storage and surface
    // chart interpolation. Sampling exactly at the limit can reject valid
    // large-radius edges after rounding their shared positions.
    const double chord = .0005 / unitScale_;
    auto samples = sampleCurve(*curve, first, last, chord, 4097);
    if (samples.size() < 2 ||
        glm::length(samples.front().point - *a) > tolerance ||
        glm::length(samples.back().point - *b) > tolerance) {
      error = "Edge sampling failed or exceeded its budget";
      return std::nullopt;
    }
    // All faces using the edge read the same cache entry, including any
    // additional pole whose native parameter was witnessed inside this trim.
    const double direction = sense == "T" ? 1 : -1;
    for (const auto &pole : features.poles) {
      if (glm::length(pole - *a) <= tolerance ||
          glm::length(pole - *b) <= tolerance)
        continue;
      bool searchExceeded = false;
      const auto root = findBrepEdgeParameter(*curve, pole, samples, tolerance,
                                              chord, searchExceeded);
      if (searchExceeded) {
        error = "Spherical edge pole search exceeds its candidate budget";
        return std::nullopt;
      }
      if (!root)
        continue;
      const double parameter =
          parameterInBrepTrim(*root, first, direction, curve->period);
      if (direction * (parameter - first) <= 0 ||
          direction * (last - parameter) <= 0)
        continue;
      auto after = std::ranges::lower_bound(samples, direction * parameter, {},
                                            [direction](const CurveSample &s) {
                                              return direction * s.parameter;
                                            });
      const auto coincides = [&](const CurveSample &s) {
        return glm::length(s.point - pole) <= tolerance ||
               glm::vec3(s.point) == glm::vec3(pole);
      };
      if (after != samples.end() && coincides(*after))
        after->point = pole;
      else if (after != samples.begin() && coincides(*(after - 1)))
        (after - 1)->point = pole;
      else {
        if (samples.size() >= 4097) {
          error = "Edge pole insertion exceeds the shared edge sample budget";
          return std::nullopt;
        }
        samples.insert(after, {parameter, pole});
      }
    }
    BrepEdge result{*start, *end, *geometry, sense == "T", {}};
    if (!features.splineSurfaces.empty()) {
      try {
        refineBrepSplineEdge(result, *curve, features.splineSurfaces, charts,
                             angle, samples);
      } catch (const std::runtime_error &failure) {
        error = failure.what();
        return std::nullopt;
      }
    }
    for (const auto &sample : samples)
      result.points.emplace_back(sample.point);
    // Adjacent edges and faces use exactly the authored vertex positions.
    result.points.front() = glm::vec3(*a);
    result.points.back() = glm::vec3(*b);
    return result;
  }

  bool collectBrepEdgeFeatures(std::span<const uint32_t> faces,
                               BrepEdgeFeatureMap &edgeFeatures,
                               BrepSurfaceCharts &surfaceCharts,
                               std::optional<double> angle,
                               std::string &error) const {
    size_t uses = 0;
    for (uint32_t faceRef : faces) {
      checkCancellation();
      const auto *face = entity(faceRef);
      const auto surfaceRef = face ? firstRef(*face, 1) : std::nullopt;
      const auto *surface = surfaceRef ? entity(*surfaceRef) : nullptr;
      if (!face || face->type != "IFCADVANCEDFACE" || !surface)
        continue;
      const bool spline = isBrepSpline(*surface);
      if (!spline && surface->type != "IFCSPHERICALSURFACE" &&
          surface->type != "IFCSURFACEOFREVOLUTION")
        continue;
      if (!surfaceCharts.contains(*surfaceRef)) {
        std::vector<detail::ParametricSurface> charts;
        if (!detail::readIfcSurfaceCharts(entities_, *surfaceRef, unitScale_,
                                          angle, charts, error, stop_)) {
          error = "Face #" + std::to_string(faceRef) + ": " + error;
          return false;
        }
        surfaceCharts.emplace(*surfaceRef, std::move(charts));
      }
      std::vector<glm::dvec3> poles;
      bool hasCreases = false;
      for (const auto &chart : surfaceCharts.at(*surfaceRef)) {
        hasCreases |=
            spline && (!chart.creaseU.empty() || !chart.creaseV.empty());
        const auto &spheroid = chart.sphere ? chart.sphere : chart.revolvedSpheroid;
        if (spheroid) {
          const auto &f = spheroid->frame;
          poles.push_back(f.origin + spheroid->polarRadius * f.z);
          poles.push_back(f.origin - spheroid->polarRadius * f.z);
        }
        if (chart.radialGraph)
          poles.push_back(chart.radialGraph->frame.origin);
      }
      if (poles.empty() && !hasCreases)
        continue;
      const auto bounds = asList(argAt(*face, 0));
      if (bounds.size() > 4096)
        continue;
      for (const auto &boundValue : bounds) {
        const auto boundRef = refValue(&boundValue);
        const auto *bound = boundRef ? entity(*boundRef) : nullptr;
        const auto loopRef = bound ? firstRef(*bound, 0) : std::nullopt;
        const auto *loop = loopRef ? entity(*loopRef) : nullptr;
        if (!loop || loop->type != "IFCEDGELOOP")
          continue;
        const auto oriented = asList(argAt(*loop, 0));
        if (oriented.size() > 8192)
          continue;
        for (const auto &useValue : oriented) {
          if (++uses > 1'000'000) {
            error = "B-rep edge feature use budget exceeded";
            return false;
          }
          if (uses % 1024 == 0)
            checkCancellation();
          const auto useRef = refValue(&useValue);
          const auto *use = useRef ? entity(*useRef) : nullptr;
          const auto edgeRef = use && use->type == "IFCORIENTEDEDGE"
                                   ? firstRef(*use, 2)
                                   : std::nullopt;
          if (!edgeRef)
            continue;
          auto &features = edgeFeatures[*edgeRef];
          auto &candidates = features.poles;
          for (const auto &pole : poles)
            if (std::ranges::find(candidates, pole) == candidates.end()) {
              if (candidates.size() >= 4) {
                error = "Edge #" + std::to_string(*edgeRef) +
                        " has too many incident pole candidates";
                return false;
              }
              candidates.push_back(pole);
            }
          if (hasCreases &&
              std::ranges::find(features.splineSurfaces, *surfaceRef) ==
                  features.splineSurfaces.end()) {
            if (features.splineSurfaces.size() == 2) {
              error = "Edge #" + std::to_string(*edgeRef) +
                      " has too many incident spline surfaces";
              return false;
            }
            features.splineSurfaces.push_back(*surfaceRef);
          }
        }
      }
    }
    return true;
  }

  std::optional<ParametricCurve>
  readBrepPcurve(uint32_t pcRef, uint32_t surfaceRef,
                std::optional<double> radians) const {
    const auto *pc = entity(pcRef);
    const auto representationRef = pc ? firstRef(*pc, 1) : std::nullopt;
    const auto *representation =
        representationRef ? entity(*representationRef) : nullptr;
    if (!pc || pc->type != "IFCPCURVE" || firstRef(*pc, 0) != surfaceRef ||
        !representation)
      return std::nullopt;
    auto parameterCurve = representationRef;
    if (representation->type == "IFCDEFINITIONALREPRESENTATION") {
      const auto items = asList(argAt(*representation, 3));
      parameterCurve =
          items.size() == 1 ? refValue(&items.front()) : std::nullopt;
    }
    if (!parameterCurve)
      return std::nullopt;
    std::string error;
    auto curve = detail::readIfcCurve(entities_, *parameterCurve, unitScale_,
                                      radians, error, {}, stop_);
    return curve && curve->domain && curve->dimension == 2 ? std::move(curve)
                                                           : std::nullopt;
  }

  std::vector<uint32_t> brepPcurveReferences(uint32_t geometryRef,
                                            uint32_t surfaceRef) const {
    const auto *geometry = entity(geometryRef);
    if (!geometry)
      return {};
    auto references = std::vector<uint32_t>{};
    if (geometry->type == "IFCPCURVE")
      references.push_back(geometry->id);
    else if (geometry->type == "IFCSURFACECURVE" ||
             geometry->type == "IFCINTERSECTIONCURVE" ||
             geometry->type == "IFCSEAMCURVE")
      references = refList(argAt(*geometry, 1));
    std::erase_if(references, [&](uint32_t ref) {
      const auto *pc = entity(ref);
      return !pc || pc->type != "IFCPCURVE" || firstRef(*pc, 0) != surfaceRef;
    });
    return references;
  }

  std::optional<BrepChartLifts>
  readBrepChartLifts(const BrepEdge &edge, uint32_t surfaceRef,
                     const detail::ParametricSurface &surface,
                     std::optional<double> angle, std::string &error) const {
    const auto *geometry = entity(edge.geometry);
    if (!geometry) {
      error = "Missing edge geometry";
      return std::nullopt;
    }
    const auto references = brepPcurveReferences(edge.geometry, surfaceRef);
    const size_t required = geometry->type == "IFCSEAMCURVE" ? 2 : 1;
    if (!references.empty() && references.size() != required) {
      error = required == 2 ? "Seam curve requires two pcurves on its face basis"
                            : "Ambiguous pcurves on the face basis";
      return std::nullopt;
    }
    BrepChartLifts lifts;
    for (uint32_t ref : references) {
      const auto curve = readBrepPcurve(ref, surfaceRef, angle);
      if (!curve) {
        error = "Expected a bounded 2D curve for pcurve #" + std::to_string(ref);
        return std::nullopt;
      }
      try {
        lifts.push_back(detail::liftIfcBrepPcurve(surface, *curve, edge.points,
                                                edge.sameSense, unitScale_,
                                                stop_));
      } catch (const std::runtime_error &failure) {
        error = "Pcurve #" + std::to_string(ref) + ": " + failure.what();
        return std::nullopt;
      }
    }
    return lifts;
  }

  bool buildSplineBrepChart(uint32_t surfaceRef,
                            const detail::ParametricSurface &surface,
                            const BrepEdges &edgeCache,
                            const std::vector<BrepChartBound> &bounds,
                            std::optional<double> angle, bool explicitOuter,
                            std::vector<std::vector<glm::vec3>> &loops,
                            std::vector<detail::CurvedFaceChartLoop> &charts,
                            std::string &error) const {
    struct EdgeLifts {
      BrepChartLifts lifts;
      size_t bound = 0;
      bool forward = false;
      unsigned uses = 0;
      bool inferred = false;
      bool oppositeUsesInBound = true;
    };
    std::unordered_map<uint32_t, EdgeLifts> edges;
    bool authored = false;
    for (size_t i = 0; i < bounds.size(); ++i)
      for (const auto &use : bounds[i].uses) {
        checkCancellation();
        auto [entry, inserted] = edges.try_emplace(use.edge);
        auto &data = entry->second;
        if (inserted) {
          auto lifts = readBrepChartLifts(edgeCache.at(use.edge), surfaceRef,
                                          surface, angle, error);
          if (!lifts) {
            error = "Edge #" + std::to_string(use.edge) + ": " + error;
            return false;
          }
          authored |= !lifts->empty();
          data = {std::move(*lifts), i, use.forward, 0};
        } else {
          data.oppositeUsesInBound &=
              data.bound == i && data.forward != use.forward;
        }
        ++data.uses;
      }
    if (!authored)
      return true;
    if (bounds.size() != loops.size()) {
      error = "Authored spline chart requires edge-loop bounds";
      return false;
    }

    const glm::dvec2 periods = surface.periods;
    const glm::dvec2 spans{surface.uDomain->second - surface.uDomain->first,
                           surface.vDomain->second - surface.vDomain->first};
    const auto sameParameter = [&](glm::dvec2 a, glm::dvec2 b) {
      for (unsigned axis = 0; axis < 2; ++axis) {
        if (!std::isfinite(a[axis]) || !std::isfinite(b[axis]))
          return false;
        const double tolerance =
            spans[axis] * 1e-7 +
            std::max(std::abs(a[axis]), std::abs(b[axis])) *
                (8 * std::numeric_limits<double>::epsilon());
        if (!(std::abs(a[axis] - b[axis]) <= tolerance))
          return false;
      }
      return true;
    };
    const auto periodShift = [&](glm::dvec2 point, glm::dvec2 anchor) {
      glm::dvec2 shift(0);
      for (unsigned axis = 0; axis < 2; ++axis)
        if (periods[axis] > 0)
          shift[axis] =
              std::round((anchor[axis] - point[axis]) / periods[axis]) *
              periods[axis];
      return shift;
    };
    const auto seamTranslation =
        [&](glm::dvec2 delta) -> std::optional<glm::dvec2> {
      for (unsigned axis = 0; axis < 2; ++axis) {
        glm::dvec2 candidate(0);
        candidate[axis] = std::copysign(periods[axis], delta[axis]);
        if (periods[axis] > 0 && sameParameter(delta, candidate))
          return candidate;
      }
      return std::nullopt;
    };
    for (auto &[ref, data] : edges) {
      checkCancellation();
      if (data.uses == 2 && data.lifts.size() != 1 &&
          !data.oppositeUsesInBound) {
        error = "Spline seam requires opposite edge uses in the same bound";
        return false;
      }
      if (data.lifts.empty() && data.uses <= 2) {
        try {
          data.lifts.push_back(detail::projectIfcBrepSplineEdge(
              surface, edgeCache.at(ref).points, unitScale_, stop_));
          data.inferred = true;
        } catch (const std::runtime_error &failure) {
          error = "Edge #" + std::to_string(ref) + ": " + failure.what();
          return false;
        }
      }
      if (!data.inferred && data.lifts.size() != data.uses) {
        error = "Edge #" + std::to_string(ref) +
                " requires one pcurve per edge use in the authored chart";
        return false;
      }
      if (data.lifts.size() != 2)
        continue;
      const auto &a = data.lifts[0], &b = data.lifts[1];
      const auto translation = seamTranslation(b.front() - a.front());
      if (!translation) {
        error = "Seam pcurves must differ by exactly one certified period";
        return false;
      }
      for (size_t k = 0; k < a.size(); ++k)
        if (!sameParameter(b[k], a[k] + *translation)) {
          error = "Seam pcurves disagree along their shared edge";
          return false;
        }
    }

    std::vector<uint8_t> anchored(bounds.size());
    for (size_t i = 0; i < bounds.size(); ++i) {
      const auto &uses = bounds[i].uses;
      if (uses.empty()) {
        error = "Authored spline chart requires edge-loop bounds";
        return false;
      }
      // Start from an authored use even if the source loop begins on a
      // 3D-only edge. Only inferred coordinates may be translated to meet it.
      const auto anchor = std::ranges::find_if(
          uses, [&](const auto &use) { return !edges.at(use.edge).inferred; });
      anchored[i] = anchor != uses.end();
      const size_t start = anchored[i] ? anchor - uses.begin() : 0;
      size_t sampleOffset = 0;
      for (const auto &use : std::span(uses).first(start))
        sampleOffset += edgeCache.at(use.edge).points.size() - 1;
      const auto &firstUse = uses[start];
      std::optional<detail::CurvedFaceChartLoop> selected;
      const auto &initial = edges.at(firstUse.edge).lifts;
      for (size_t first = 0; first < initial.size(); ++first) {
        detail::CurvedFaceChartLoop candidate;
        candidate.vertices.reserve(loops[i].size());
        std::unordered_map<uint32_t, size_t> usedLifts;
        std::unordered_map<uint32_t, glm::dvec2> inferredSeams;
        const auto endpoint = [](const auto &lift, bool forward) {
          return forward ? lift.front() : lift.back();
        };
        glm::dvec2 last = endpoint(initial[first], firstUse.forward);
        for (size_t offset = 0; offset < uses.size(); ++offset) {
          const auto &use = uses[(start + offset) % uses.size()];
          const auto &data = edges.at(use.edge);
          const auto &lifts = data.lifts;
          glm::dvec2 shift(0);
          if (data.inferred)
            shift = periodShift(endpoint(lifts.front(), use.forward), last);
          const auto match = std::ranges::find_if(lifts, [&](const auto &lift) {
            return sameParameter(last, endpoint(lift, use.forward) + shift);
          });
          if (match == lifts.end())
            break;
          if (data.inferred && data.uses == 2) {
            const auto [prior, inserted] =
                inferredSeams.try_emplace(use.edge, shift);
            if (!inserted && !seamTranslation(shift - prior->second))
              break;
          }
          if (lifts.size() == 2) {
            const auto liftIndex = static_cast<size_t>(match - lifts.begin());
            const auto [prior, inserted] =
                usedLifts.try_emplace(use.edge, liftIndex);
            if (!inserted && prior->second == liftIndex)
              break;
          }
          if (data.inferred) {
            candidate.vertices.push_back(last);
            for (size_t sample = 1; sample + 1 < match->size(); ++sample) {
              const auto index =
                  use.forward ? sample : match->size() - 1 - sample;
              candidate.vertices.push_back((*match)[index] + shift);
            }
          } else if (use.forward)
            candidate.vertices.insert(candidate.vertices.end(), match->begin(),
                                      match->end() - 1);
          else
            candidate.vertices.insert(candidate.vertices.end(), match->rbegin(),
                                      match->rend() - 1);
          last = endpoint(*match, !use.forward) + shift;
        }
        if (candidate.vertices.size() != loops[i].size())
          continue;
        const auto begin = candidate.vertices.front();
        candidate.closure = begin + periodShift(begin, last);
        if (!sameParameter(last, candidate.closure))
          continue;
        if (selected) {
          error = "Ambiguous continuous pcurve chart for spline bound";
          return false;
        }
        selected = std::move(candidate);
      }
      if (!selected) {
        error = "Pcurve lifts do not connect in the spline chart";
        return false;
      }
      charts.push_back(std::move(*selected));
      if (bounds[i].reversed)
        std::rotate(loops[i].begin(), loops[i].end() - 1, loops[i].end());
      std::rotate(loops[i].begin(), loops[i].begin() + sampleOffset,
                  loops[i].end());
    }
    if (explicitOuter && (periods.x || periods.y) &&
        std::ranges::find(anchored, uint8_t{0}) != anchored.end()) {
      if (std::ranges::any_of(charts, [](const auto &chart) {
            return chart.closure != chart.vertices.front();
          })) {
        error = "Explicit periodic spline trim loop winds around its chart";
        return false;
      }
      try {
        const auto shifts = detail::placeIfcBrepPeriodicTrimLoops(
            charts, anchored, periods, stop_);
        for (size_t i = 0; i < charts.size(); ++i) {
          if (shifts[i] == glm::dvec2(0))
            continue;
          for (auto &uv : charts[i].vertices)
            uv += shifts[i];
          charts[i].closure += shifts[i];
        }
      } catch (const std::runtime_error &failure) {
        error = failure.what();
        return false;
      }
    }
    return true;
  }

  double polarSeamTolerance(const detail::ParametricSurface &surface) const {
    const double radius = surface.sphere ? surface.sphere->radius
                                         : surface.radialGraph->maxRadius;
    return std::max(1e-7 / unitScale_, radius * 4e-7);
  }

  bool validateSphericalBrepSeam(const BrepEdge &edge, uint32_t surfaceRef,
                                 const detail::ParametricSurface &surface,
                                 const Entity &seam,
                                 std::pair<double, double> &extent,
                                 std::string &error) const {
    const auto &sphere = *surface.sphere;
    const auto &f = sphere.frame;
    const double tolerance = polarSeamTolerance(surface);
    const double halfPi = std::numbers::pi / 2;
    const double radians = surface.angularScale.x;
    const double angularTolerance = tolerance / sphere.radius;
    const auto fail = [&](std::string reason) {
      error = "Spherical seam #" + std::to_string(seam.id) + ": " + reason;
      return false;
    };
    if (!(radians > 0) || !std::isfinite(radians) || edge.points.size() < 2 ||
        edge.start == edge.end)
      return fail("expected an open meridian edge");
    const auto meridianLatitude =
        [&](glm::vec3 point) -> std::optional<double> {
      const auto p = glm::dvec3(point) - f.origin;
      const double x = glm::dot(p, f.x), y = glm::dot(p, f.y),
                   z = glm::dot(p, f.z);
      if (std::abs(glm::length(p) - sphere.radius) > tolerance ||
          std::abs(y) > tolerance || x < -tolerance)
        return std::nullopt;
      return std::atan2(z, x);
    };
    const auto start = meridianLatitude(edge.points.front()),
               end = meridianLatitude(edge.points.back());
    if (!start || !end)
      return fail("edge endpoints do not lie on the placed meridian");
    if (std::abs(*end - *start) <= angularTolerance)
      return fail("edge has no meridian extent");
    const double direction = *end > *start ? 1 : -1;
    double previous = *start;
    for (const auto &point : edge.points) {
      const auto latitude = meridianLatitude(point);
      if (!latitude || direction * (*latitude - previous) < -angularTolerance)
        return fail("edge does not follow the placed meridian monotonically");
      previous = *latitude;
    }

    const auto pcurves = refList(argAt(seam, 1));
    if (pcurves.size() != 2 ||
        pcurves.size() != asList(argAt(seam, 1)).size() ||
        pcurves[0] == pcurves[1])
      return fail("expected two distinct meridian pcurves");
    std::array<bool, 2> meridianSides{};
    for (const uint32_t pcRef : pcurves) {
      checkCancellation();
      const auto curve = readBrepPcurve(pcRef, surfaceRef, radians);
      if (!curve)
        return fail("pcurve #" + std::to_string(pcRef) +
                    " requires a bounded 2D meridian");
      const auto [first, last] = *curve->domain;
      const auto samples = sampleCurve(*curve, first, last,
                                       angularTolerance / radians * .25, 4097);
      if (samples.size() < 2)
        return fail("meridian pcurve exceeds its sampling budget");
      const double u = samples.front().point.x * radians;
      const size_t side = std::abs(u) <= angularTolerance ? 0 : 1;
      const double expectedU = side * 2 * std::numbers::pi;
      const double expectedStart = edge.sameSense ? *start : *end;
      const double expectedEnd = edge.sameSense ? *end : *start;
      const double pcurveDirection = edge.sameSense ? direction : -direction;
      if (meridianSides[side] ||
          std::abs(samples.front().point.y * radians - expectedStart) >
              angularTolerance ||
          std::abs(samples.back().point.y * radians - expectedEnd) >
              angularTolerance)
        return fail(
            "meridian pcurve endpoints or direction disagree with its edge");
      previous = expectedStart;
      for (const auto &sample : samples) {
        const double latitude = sample.point.y * radians;
        if (std::abs(sample.point.x * radians - expectedU) > angularTolerance ||
            std::abs(latitude) > halfPi + angularTolerance ||
            pcurveDirection * (latitude - previous) < -angularTolerance)
          return fail("pcurves must follow opposite native U chart ends");
        previous = latitude;
      }
      meridianSides[side] = true;
    }
    extent = {*start, *end};
    return true;
  }

  bool validateRevolvedBrepSeam(const BrepEdge &edge, uint32_t surfaceRef,
                                const detail::ParametricSurface &surface,
                                const Entity &seam,
                                std::pair<double, double> &extent,
                                std::string &error) const {
    const auto &graph = *surface.radialGraph;
    const double tolerance = polarSeamTolerance(surface);
    const double radians = surface.angularScale.x;
    const double uTolerance = 1e-7 / radians;
    const auto fail = [&](std::string reason) {
      error = "Revolved seam #" + std::to_string(seam.id) + ": " + reason;
      return false;
    };
    if (!(radians > 0) || !std::isfinite(radians) || edge.points.size() < 2 ||
        edge.start == edge.end)
      return fail("expected an open meridian edge");
    const auto radiusAt = [&](glm::vec3 point) -> std::optional<double> {
      const auto uv = graph.inverse(glm::dvec3(point));
      if (!uv || std::abs(uv->y) > tolerance || uv->x < -tolerance)
        return std::nullopt;
      return uv->x;
    };
    const auto firstRadius = radiusAt(edge.points.front()),
               lastRadius = radiusAt(edge.points.back());
    if (!firstRadius || !lastRadius ||
        std::abs(*lastRadius - *firstRadius) <= tolerance)
      return fail("edge has no zero-angle meridian extent");
    const double radialDirection = *lastRadius > *firstRadius ? 1. : -1.;
    double previousRadius = *firstRadius;
    for (const auto &point : edge.points) {
      const auto radius = radiusAt(point);
      if (!radius || radialDirection * (*radius - previousRadius) < -tolerance)
        return fail("the shared edge must follow the zero-angle meridian");
      previousRadius = *radius;
    }
    const auto pcurves = refList(argAt(seam, 1));
    if (pcurves.size() != 2 ||
        pcurves.size() != asList(argAt(seam, 1)).size() ||
        pcurves[0] == pcurves[1])
      return fail("expected two distinct meridian pcurves");
    const auto start =
        glm::dvec3(edge.sameSense ? edge.points.front() : edge.points.back());
    const auto end =
        glm::dvec3(edge.sameSense ? edge.points.back() : edge.points.front());
    std::array<bool, 2> sides{};
    for (const auto pcRef : pcurves) {
      checkCancellation();
      const auto curve = readBrepPcurve(pcRef, surfaceRef, radians);
      if (!curve)
        return fail("invalid bounded 2D pcurve #" + std::to_string(pcRef));
      const auto [first, last] = *curve->domain;
      const auto samples =
          sampleCurve(*curve, first, last, uTolerance * .25, 4097);
      if (samples.size() < 2)
        return fail("meridian pcurve exceeds its sampling budget");
      const auto a = samples.front().point, b = samples.back().point;
      const size_t side = std::abs(a.x) <= uTolerance ? 0 : 1;
      const double fixedU = side * surface.periods.x;
      const auto p = surface.point(a.x, a.y), q = surface.point(b.x, b.y);
      if (sides[side] || !p || !q || glm::length(*p - start) > tolerance ||
          glm::length(*q - end) > tolerance || a.y == b.y)
        return fail("meridian pcurve endpoints disagree with the shared edge");
      const double direction = b.y > a.y ? 1. : -1.;
      const double vTolerance = std::abs(b.y - a.y) * 1e-8;
      double previous = a.y;
      for (const auto &sample : samples) {
        const auto uv = sample.point;
        if (std::abs(uv.x - fixedU) > uTolerance ||
            direction * (uv.y - previous) < -vTolerance ||
            uv.y < std::min(a.y, b.y) - vTolerance ||
            uv.y > std::max(a.y, b.y) + vTolerance)
          return fail("pcurves must follow opposite native U chart ends");
        previous = uv.y;
      }
      sides[side] = true;
    }
    extent = {*firstRadius, *lastRadius};
    return true;
  }

  bool buildBrepPolarSeam(std::span<const BrepSeamUse> uses,
                          const BrepEdges &edgeCache, uint32_t surfaceRef,
                          const detail::ParametricSurface &surface,
                          std::vector<std::vector<glm::vec3>> &loops,
                          std::vector<glm::vec3> &seam,
                          std::string &error) const {
    const auto fail = [&](std::string reason) {
      error = std::move(reason);
      return false;
    };
    std::unordered_map<uint32_t, const BrepSeamUse *> firstUses;
    std::vector<const BrepSeamUse *> paired;
    for (const auto &use : uses) {
      const auto [it, first] = firstUses.emplace(use.edge, &use);
      if (first)
        continue;
      const auto *other = it->second;
      if (!other || use.forward == other->forward || use.bound != other->bound)
        return fail("Polar seam requires two opposite uses in one outer bound");
      paired.push_back(other);
      paired.push_back(&use);
      it->second = nullptr;
    }
    // A seam-typed edge used only once on this face can belong to an adjoining
    // face. Only repeated edge identities form the two sides of this cut.
    if (paired.empty())
      return true;
    const auto &first = *paired.front();
    size_t seamSamples = 0;
    for (const auto *use : paired) {
      if (use->bound != first.bound || (!use->outer && loops.size() > 1))
        return fail("Polar seam requires two opposite uses in one outer bound");
      seamSamples += use->sampleCount;
    }

    const auto &outer = loops.front();
    if (seamSamples > outer.size())
      return fail("Polar seam samples exceed their outer bound");
    const bool trimmed = seamSamples < outer.size();
    if (!surface.sphere && !trimmed)
      return fail("Revolved seam requires an apex and a closed rim");
    std::ranges::sort(paired, {}, [](const auto *use) { return use->firstSample; });
    const auto after = [&](const BrepSeamUse &use) {
      return (use.firstSample + use.sampleCount) % outer.size();
    };
    std::optional<size_t> start;
    for (size_t i = 0; i < paired.size(); ++i) {
      const auto &before = *paired[(i + paired.size() - 1) % paired.size()];
      const auto &current = *paired[i];
      if (trimmed && after(before) != current.firstSample) {
        if (start)
          return fail("Trimmed polar seam requires one contiguous closed rim");
        start = i;
      } else if (!trimmed && before.edge == current.edge && !start) {
        start = i;
      }
    }
    if (!start)
      return fail("Polar seam segments do not form two opposite runs");
    std::rotate(paired.begin(), paired.begin() + *start, paired.end());
    const size_t segments = paired.size() / 2;
    for (size_t i = 0; i < segments; ++i)
      if (paired[i]->edge != paired[paired.size() - 1 - i]->edge)
        return fail("Polar seam segments must return in reverse edge order");

    // The single gap of a trimmed face is its rim. The run after that gap
    // reaches the pole, so the other run is already oriented pole to rim.
    const auto chain = std::span(paired).subspan(trimmed ? segments : 0, segments);
    const double tolerance = polarSeamTolerance(surface) /
                             (surface.sphere ? surface.sphere->radius : 1.);
    std::optional<double> firstParameter, previousParameter;
    double direction = 0;
    uint32_t previousVertex = 0;
    std::unordered_set<uint32_t> vertices;
    seam.reserve(seamSamples / 2 + 1);
    for (const auto *use : chain) {
      checkCancellation();
      const auto &edge = edgeCache.at(use->edge);
      const auto firstVertex = use->forward ? edge.start : edge.end;
      const auto lastVertex = use->forward ? edge.end : edge.start;
      if (!previousVertex)
        vertices.insert(firstVertex);
      if ((previousVertex && firstVertex != previousVertex) ||
          !vertices.insert(lastVertex).second)
        return fail("Polar seam segments must form a single open edge chain");
      previousVertex = lastVertex;
      std::pair<double, double> extent;
      const auto &geometry = *entity(edge.geometry);
      const bool valid = surface.sphere
                             ? validateSphericalBrepSeam(edge, surfaceRef, surface,
                                                         geometry, extent, error)
                             : validateRevolvedBrepSeam(edge, surfaceRef, surface,
                                                        geometry, extent, error);
      if (!valid)
        return false;
      if (!use->forward)
        std::swap(extent.first, extent.second);
      if (!firstParameter) {
        firstParameter = extent.first;
        direction = extent.second > extent.first ? 1. : -1.;
      }
      if ((previousParameter &&
           std::abs(extent.first - *previousParameter) > tolerance) ||
          direction * (extent.second - extent.first) <= tolerance)
        return fail("Polar seam segments must follow one meridian monotonically");
      previousParameter = extent.second;
      if (use->forward)
        seam.insert(seam.end(), edge.points.begin(), edge.points.end() - 1);
      else
        seam.insert(seam.end(), edge.points.rbegin(), edge.points.rend() - 1);
    }
    const auto &lastEdge = edgeCache.at(chain.back()->edge);
    seam.push_back(chain.back()->forward ? lastEdge.points.back()
                                         : lastEdge.points.front());

    if (surface.sphere) {
      const auto atPole = [&](double angle) {
        return std::abs(std::abs(angle) - std::numbers::pi / 2.) <= tolerance;
      };
      if (trimmed ? !atPole(*firstParameter) || atPole(*previousParameter)
                  : !atPole(*firstParameter) || !atPole(*previousParameter) ||
                        std::abs(*firstParameter + *previousParameter) > tolerance)
        return fail(trimmed ? "Trimmed polar seam must connect a pole to a closed rim"
                            : "Spherical seam must connect the two placed poles");
    } else if (std::abs(*firstParameter) > tolerance || *previousParameter <= tolerance) {
      return fail("Revolved seam must connect its apex to a closed rim");
    }
    if (trimmed) {
      const size_t begin = after(*chain.back());
      const size_t count = outer.size() - seamSamples;
      if (count < 3)
        return fail("Trimmed polar seam requires a closed rim");
      std::vector<glm::vec3> rim;
      rim.reserve(count);
      for (size_t i = 0; i < count; ++i)
        rim.push_back(outer[(begin + i) % outer.size()]);
      loops.front() = std::move(rim);
    }
    return true;
  }

  // Some exporters write each face with its own nearly coincident points,
  // and subdivide only one side of a shared edge. Retry failed plain faceted
  // shells using the authored precision, never bridging a missing face.
  bool stitchFacetedShell(std::map<uint32_t, StyledFaceGroup> &groups,
                          manifold::MeshGL64 &mesh,
                          const std::map<std::array<float, 3>, uint32_t> &vertices,
                          double precision) const {
    if (!(precision > 0) || !std::isfinite(precision))
      return false;
    checkCancellation();
    mesh.tolerance = precision;
    mesh.Merge(); // Propose welds only along unmatched edges.
    mesh.tolerance = 0;
    std::vector<uint32_t> canonical(vertices.size());
    std::iota(canonical.begin(), canonical.end(), 0u);
    const auto root = [&](uint32_t v) {
      while (canonical[v] != v) {
        canonical[v] = canonical[canonical[v]];
        v = canonical[v];
      }
      return v;
    };
    for (size_t i = 0; i < mesh.mergeFromVert.size(); ++i)
      canonical[root(static_cast<uint32_t>(mesh.mergeFromVert[i]))] =
          root(static_cast<uint32_t>(mesh.mergeToVert[i]));
    mesh.mergeFromVert.clear();
    mesh.mergeToVert.clear();
    mesh.triVerts.clear();
    const auto point = [&](uint32_t index) {
      const auto *p = mesh.vertProperties.data() + 3 * size_t(index);
      return glm::dvec3(p[0], p[1], p[2]);
    };
    for (uint32_t v = 0; v < canonical.size(); ++v) {
      canonical[v] = root(v);
      // Merge can suggest transitive welds or apply its own minimum
      // tolerance. Enforce the IFC distance for every moved point.
      if (glm::length(point(v) - point(canonical[v])) > precision)
        return false;
    }

    using Edge = std::pair<uint32_t, uint32_t>;
    std::set<Edge> open;
    const auto addEdge = [&](uint32_t a, uint32_t b) {
      return open.erase({b, a}) != 0 || open.emplace(a, b).second;
    };
    const auto normal = [](const TriangleVertices &t) {
      const auto &p = t.positions;
      return glm::cross(glm::dvec3(p[1]) - glm::dvec3(p[0]),
                        glm::dvec3(p[2]) - glm::dvec3(p[0]));
    };
    size_t count = 0;
    for (auto &[_, group] : groups) {
      for (auto &triangle : group.triangles) {
        if (++count % 1024 == 0)
          checkCancellation();
        const auto before = normal(triangle);
        auto &ids = triangle.sourceVertexIds;
        for (size_t i = 0; i < 3; ++i) {
          auto &p = triangle.positions[i];
          const uint32_t v = canonical[vertices.at({p.x, p.y, p.z})];
          p = glm::vec3(point(v));
          ids[i] = v + 1;
        }
        if (glm::dot(before, normal(triangle)) <= 0 ||
            !addEdge(ids[0], ids[1]) || !addEdge(ids[1], ids[2]) ||
            !addEdge(ids[2], ids[0]))
          return false;
      }
    }
    // For unmatched A->B, split only when a reverse boundary edge B->C
    // already exists and C is strictly inside AB. Continue along the chain
    // until the opposite sides have identical subdivisions.
    size_t checks = 0;
    for (auto &[_, group] : groups) {
      auto &triangles = group.triangles;
      for (size_t i = 0; i < triangles.size();) {
        if (i % 1024 == 0)
          checkCancellation();
        const auto &triangle = triangles[i];
        const auto &ids = triangle.sourceVertexIds;
        bool split = false;
        for (size_t j = 0; j < 3 && !split; ++j) {
          const uint32_t a = ids[j], b = ids[(j + 1) % 3], d = ids[(j + 2) % 3];
          if (!open.contains({a, b}))
            continue;
          const auto start = point(a - 1), edge = point(b - 1) - start;
          uint32_t c = 0;
          for (auto it = open.lower_bound({b, 0}); it != open.end() && it->first == b; ++it) {
            if (++checks > 8000000)
              return false;
            const auto delta = point(it->second - 1) - start;
            const double t = glm::dot(delta, edge) / glm::dot(edge, edge);
            if (t <= 0 || t >= 1 || glm::length(delta - t * edge) > precision)
              continue;
            if (c != 0)
              return false; // ambiguous seam
            c = it->second;
          }
          if (!c)
            continue;
          const auto make = [&](uint32_t x, uint32_t y) {
            return TriangleVertices{
                {glm::vec3(point(x - 1)), glm::vec3(point(y - 1)), glm::vec3(point(d - 1))},
                std::nullopt, {x, y, d}};
          };
          const auto left = make(a, c), right = make(c, b);
          if (++count > 1000000 || glm::dot(normal(left), normal(triangle)) <= 0 ||
              glm::dot(normal(right), normal(triangle)) <= 0 || !addEdge(a, c))
            return false;
          open.erase({a, b});
          open.erase({b, c});
          triangles[i] = right;
          triangles.push_back(left);
          split = true;
        }
        if (!split) {
          for (uint32_t id : ids)
            mesh.triVerts.push_back(id - 1);
          ++i;
        }
      }
    }
    return open.empty();
  }

  std::vector<MeshGroup> appendBrepGeometry(const Entity &item, double precision) {
    const auto fail = [&](std::string reason) -> std::vector<MeshGroup> {
      conversionErrors_[item.id] = std::move(reason);
      return {};
    };
    const bool surfaceModel = item.type == "IFCSHELLBASEDSURFACEMODEL";
    const bool advancedBrep = item.type == "IFCADVANCEDBREP" ||
                              item.type == "IFCADVANCEDBREPWITHVOIDS";
    const bool hasVoids = item.type == "IFCFACETEDBREPWITHVOIDS" ||
                          item.type == "IFCADVANCEDBREPWITHVOIDS";
    std::vector<uint32_t> shells;
    if (surfaceModel) {
      shells = refList(argAt(item, 0));
      if (shells.empty() || shells.size() > 65536 ||
          shells.size() != asList(argAt(item, 0)).size())
        return fail("Invalid or excessive surface shells");
    } else {
      const auto outer = firstRef(item, 0);
      if (!outer)
        return fail("Missing B-rep outer shell");
      shells.push_back(*outer);
    }
    if (hasVoids) {
      const auto voids = refList(argAt(item, 1));
      if (voids.empty() || voids.size() > 128 ||
          voids.size() != asList(argAt(item, 1)).size())
        return fail("Invalid or excessive B-rep void shells");
      shells.insert(shells.end(), voids.begin(), voids.end());
    }
    const auto baseColor = styleColorByItem_.contains(item.id)
                               ? styleColorByItem_.at(item.id)
                               : defaultColor();
    std::map<uint32_t, StyledFaceGroup> groups;
    BrepSurfaceCharts surfaceCharts;
    std::unordered_set<uint32_t> shellIds, faceIds;
    std::vector<manifold::Manifold> solids;
    const auto angle = (surfaceModel || advancedBrep)
                           ? projectPlaneAngleScale()
                           : std::nullopt;
    size_t triangleCount = 0, edgeSampleCount = 0;
    bool explicitCurveRecovery = false;
    uint32_t nextShellVertexId = 1;
    for (size_t shellIndex = 0; shellIndex < shells.size(); ++shellIndex) {
      checkCancellation();
      const uint32_t shellRef = shells[shellIndex];
      const auto *shell = entity(shellRef);
      if (!shell || (shell->type != "IFCCLOSEDSHELL" &&
                     !(surfaceModel && shell->type == "IFCOPENSHELL")) ||
          !shellIds.insert(shellRef).second)
        return fail("Invalid or repeated shell #" +
                    std::to_string(shellRef));
      const auto faces = refList(argAt(*shell, 0));
      if (faces.empty() || faces.size() > 65536 ||
          faces.size() != asList(argAt(*shell, 0)).size())
        return fail("Invalid or excessive faces in shell #" +
                    std::to_string(shellRef));
      const auto *firstFace = entity(faces.front());
      const bool advanced = advancedBrep ||
          (surfaceModel && firstFace && firstFace->type == "IFCADVANCEDFACE");
      std::map<std::array<float, 3>, uint32_t> shellVertexIds;
      BrepEdgeFeatureMap edgeFeatures;
      if (advanced) {
        std::string error;
        if (!collectBrepEdgeFeatures(faces, edgeFeatures, surfaceCharts, angle,
                                     error))
          return fail(error);
      }
      BrepEdges edgeCache;
      std::vector<TriangleVertices> shellTriangles;
      std::map<uint32_t, std::pair<unsigned, int>> edgeUses;
      const auto appendFace = [&](uint32_t faceRef,
                                  std::vector<TriangleVertices> &triangles) {
        if ((triangleCount += triangles.size()) > 1000000)
          return false;
        assignSurfaceVertexIds(triangles, shellVertexIds, nextShellVertexId);
        shellTriangles.insert(shellTriangles.end(), triangles.begin(),
                              triangles.end());
        const auto color = styleColorByItem_.contains(faceRef)
                               ? styleColorByItem_.at(faceRef)
                               : baseColor;
        auto &group = groups[packColor(color)];
        group.color = color;
        group.triangles.insert(group.triangles.end(), triangles.begin(),
                               triangles.end());
        return true;
      };
      for (uint32_t faceRef : faces) {
        const auto faceFail = [&](std::string reason) {
          return fail("Face #" + std::to_string(faceRef) + ": " + reason);
        };
        const auto *face = entity(faceRef);
        if (!face || face->type != (advanced ? "IFCADVANCEDFACE" : "IFCFACE") ||
            !faceIds.insert(faceRef).second)
          return faceFail("Invalid or repeated face");
        if (!advanced) {
          std::string reason;
          auto triangles = readPlanarSurfaceFace(faceRef, reason, 0.);
          if (!triangles)
            return fail(reason);
          if (!appendFace(faceRef, *triangles))
            return faceFail("Excessive triangulation");
          continue;
        }
        const auto basisRef = firstRef(*face, 1);
        const auto *basis = basisRef ? entity(*basisRef) : nullptr;
        const bool spherical = basis && basis->type == "IFCSPHERICALSURFACE";
        const bool revolved = basis && basis->type == "IFCSURFACEOFREVOLUTION";
        const bool spline = basis && isBrepSpline(*basis);
        std::vector<std::vector<glm::vec3>> loops;
        std::vector<BrepSeamUse> seamUses;
        std::vector<BrepChartBound> chartBounds;
        const auto bounds = refList(argAt(*face, 0));
        if (bounds.empty() || bounds.size() > 4096 ||
            bounds.size() != asList(argAt(*face, 0)).size())
          return faceFail("Invalid face bounds");
        bool hasOuterBound = false;
        size_t faceVertexCount = 0;
        for (uint32_t boundRef : bounds) {
          const auto *bound = entity(boundRef);
          if (!bound || (bound->type != "IFCFACEOUTERBOUND" &&
                         bound->type != "IFCFACEBOUND"))
            return faceFail("Invalid boundary #" + std::to_string(boundRef));
          const auto orientation = enumValue(argAt(*bound, 1)).value_or("");
          if (orientation != "T" && orientation != "F")
            return faceFail("Invalid boundary orientation");
          const auto loopRef = firstRef(*bound, 0);
          const auto *poly = loopRef ? entity(*loopRef) : nullptr;
          if (poly && poly->type == "IFCVERTEXLOOP") {
            const auto vertexRef = firstRef(*poly, 0);
            const auto *vertex = vertexRef ? entity(*vertexRef) : nullptr;
            const auto pointRef = vertex && vertex->type == "IFCVERTEXPOINT"
                                      ? firstRef(*vertex, 0)
                                      : std::nullopt;
            const auto point =
                pointRef ? readBrepPoint(*pointRef) : std::nullopt;
            if (!point || !std::isfinite(point->x) ||
                !std::isfinite(point->y) || !std::isfinite(point->z))
              return faceFail("Vertex loop requires a finite 3D vertex point");
            if (++faceVertexCount > 8192)
              return faceFail("Face exceeds its boundary vertex budget");
            if (bound->type == "IFCFACEOUTERBOUND") {
              if (hasOuterBound)
                return faceFail("Multiple outer bounds");
              hasOuterBound = true;
              loops.insert(loops.begin(), {glm::vec3(*point)});
            } else
              loops.push_back({glm::vec3(*point)});
            continue;
          }
          if (!poly || poly->type != "IFCEDGELOOP")
            return faceFail("Unsupported boundary loop");
          const auto refs = refList(argAt(*poly, 0));
          if (refs.empty() || refs.size() > 8192 ||
              refs.size() != asList(argAt(*poly, 0)).size())
            return faceFail("Invalid or excessive loop entries");
          std::vector<glm::vec3> loop;
          BrepChartBound chartBound{.reversed = orientation == "F"};
          const auto firstSeamUse = seamUses.size();
          uint32_t firstVertex = 0, lastVertex = 0;
          for (uint32_t entry : refs) {
            const auto *oriented = entity(entry);
            const auto edgeRef = oriented && oriented->type == "IFCORIENTEDEDGE"
                                     ? firstRef(*oriented, 2)
                                     : std::nullopt;
            const auto sense =
                oriented ? enumValue(argAt(*oriented, 3)).value_or("") : "";
            if (!edgeRef || (sense != "T" && sense != "F"))
              return faceFail("Invalid oriented edge #" +
                              std::to_string(entry));
            if (!edgeCache.contains(*edgeRef)) {
              std::string error;
              const auto features = edgeFeatures.find(*edgeRef);
              const BrepEdgeFeatures empty;
              const auto candidates =
                  features != edgeFeatures.end() ? &features->second : &empty;
              auto edge = readBrepEdge(*edgeRef, *candidates, surfaceCharts,
                                       angle, explicitCurveRecovery, error);
              if (!edge)
                return faceFail("Edge #" + std::to_string(*edgeRef) + ": " +
                                error);
              edgeSampleCount += edge->points.size();
              if (edgeSampleCount > 1000000)
                return faceFail("B-rep exceeds its shared edge sample budget");
              edgeCache.emplace(*edgeRef, std::move(*edge));
            }
            const auto &edge = edgeCache.at(*edgeRef);
            if (spline)
              chartBound.uses.push_back({*edgeRef, sense == orientation});
            if (spherical || revolved) {
              const auto *geometry = entity(edge.geometry);
              if (geometry && geometry->type == "IFCSEAMCURVE")
                seamUses.push_back({*edgeRef, boundRef, sense == orientation,
                                    bound->type == "IFCFACEOUTERBOUND",
                                    loop.size(), edge.points.size() - 1});
            }
            const auto start = sense == "T" ? edge.start : edge.end;
            const auto end = sense == "T" ? edge.end : edge.start;
            if (lastVertex && lastVertex != start)
              return faceFail("Edge loop is not topologically connected");
            if (!firstVertex)
              firstVertex = start;
            lastVertex = end;
            auto &use = edgeUses[*edgeRef];
            ++use.first;
            use.second += (sense == orientation ? 1 : -1);
            for (size_t i = 0; i + 1 < edge.points.size(); ++i)
              loop.push_back(
                  edge.points[sense == "T" ? i : edge.points.size() - 1 - i]);
            if (loop.size() > 8192)
              return faceFail("Face loop exceeds its vertex budget");
          }
          if (firstVertex != lastVertex)
            return faceFail("Edge loop is not closed");
          if (orientation == "F")
            for (auto &use : std::span(seamUses).subspan(firstSeamUse))
              use.firstSample =
                  (2 * loop.size() - 1 - use.firstSample - use.sampleCount) %
                  loop.size();
          faceVertexCount += loop.size();
          if (faceVertexCount > 8192)
            return faceFail("Face exceeds its boundary vertex budget");
          if (orientation == "F")
            std::ranges::reverse(loop);
          if (chartBound.reversed)
            std::ranges::reverse(chartBound.uses);
          if (bound->type == "IFCFACEOUTERBOUND") {
            if (hasOuterBound)
              return faceFail("Multiple outer bounds");
            hasOuterBound = true;
            loops.insert(loops.begin(), std::move(loop));
            if (spline)
              chartBounds.insert(chartBounds.begin(), std::move(chartBound));
          } else {
            loops.push_back(std::move(loop));
            if (spline)
              chartBounds.push_back(std::move(chartBound));
          }
        }
        std::optional<std::vector<TriangleVertices>> triangles;
        {
          const auto surfaceRef = firstRef(*face, 1);
          const auto *surface = surfaceRef ? entity(*surfaceRef) : nullptr;
          const auto sameSense = enumValue(argAt(*face, 2)).value_or("");
          if (!surface || (sameSense != "T" && sameSense != "F"))
            return faceFail("Invalid face surface or SameSense");
          if (!spherical && !revolved &&
              std::ranges::any_of(
                  loops, [](const auto &loop) { return loop.size() == 1; }))
            return faceFail(
                "Surface does not support a singular vertex-loop chart");
          if (surface->type != "IFCPLANE") {
            if (surface->type != "IFCCYLINDRICALSURFACE" &&
                surface->type != "IFCSPHERICALSURFACE" &&
                surface->type != "IFCTOROIDALSURFACE" &&
                !spline &&
                surface->type != "IFCSURFACEOFLINEAREXTRUSION" &&
                surface->type != "IFCSURFACEOFREVOLUTION")
              return faceFail("Unsupported advanced face surface " +
                              surface->type);
            std::string error;
            std::vector<detail::ParametricSurface> localCharts;
            const auto cached = surfaceCharts.find(*surfaceRef);
            if (cached == surfaceCharts.end()) {
              const bool readCharts = detail::readIfcSurfaceCharts(
                  entities_, *surfaceRef, unitScale_, angle, localCharts, error,
                  stop_);
              container::util::checkModelImportCancellation(stop_);
              if (!readCharts)
                return faceFail(error);
            }
            const auto &charts =
                cached != surfaceCharts.end() ? cached->second : localCharts;
            const detail::ParametricSurface *descriptor = &charts.front();
            if (charts.size() > 1) {
              descriptor = nullptr;
              std::string profiles;
              for (const auto &chart : charts) {
                profiles += " #" + std::to_string(chart.profileSourceId);
                if (!chart.inverse && !chart.radialGraph)
                  continue;
                const auto onChart = [&](glm::vec3 raw) {
                  container::util::checkModelImportCancellation(stop_);
                  const glm::dvec3 p(raw);
                  const auto &inverse = chart.radialGraph
                                            ? chart.radialGraph->inverse
                                            : chart.inverse;
                  const auto &evaluate = chart.radialGraph
                                             ? chart.radialGraph->point
                                             : chart.point;
                  const auto uv = inverse(p);
                  const auto q = uv ? evaluate(uv->x, uv->y) : std::nullopt;
                  const double tolerance =
                      std::max(1e-7 / unitScale_, glm::length(p) * 2e-7);
                  return q && glm::length(*q - p) <= tolerance;
                };
                if (!std::ranges::all_of(loops, [&](const auto &ring) {
                      return std::ranges::all_of(ring, onChart);
                    }))
                  continue;
                if (descriptor)
                  return faceFail("Ambiguous charts on surface #" +
                                  std::to_string(*surfaceRef) +
                                  " from profiles #" +
                                  std::to_string(descriptor->profileSourceId) +
                                  " #" + std::to_string(chart.profileSourceId));
                descriptor = &chart;
              }
              if (!descriptor)
                return faceFail(
                    "Face boundary samples match no chart on surface #" +
                    std::to_string(*surfaceRef) + " from profiles" + profiles);
            }
            std::vector<glm::vec3> polarSeam;
            if ((spherical || descriptor->radialGraph) &&
                !buildBrepPolarSeam(seamUses, edgeCache, *surfaceRef,
                                   *descriptor, loops, polarSeam, error))
              return faceFail(error);
            std::vector<detail::CurvedFaceChartLoop> authoredChart;
            if (spline &&
                !buildSplineBrepChart(*surfaceRef, *descriptor, edgeCache,
                                      chartBounds, angle, hasOuterBound, loops,
                                      authoredChart, error))
              return faceFail(error);
            const auto mesh = detail::meshIfcCurvedFace(
                *descriptor, loops, hasOuterBound, sameSense == "T", unitScale_,
                error, polarSeam, authoredChart);
            if (!mesh)
              return faceFail(error);
            triangles.emplace();
            triangles->reserve(mesh->size());
            for (const auto &triangle : *mesh)
              triangles->push_back({triangle.positions, triangle.normals});
          } else {
            if (!hasOuterBound)
              return faceFail("A planar advanced face requires an outer bound");
            const auto placementRef = firstRef(*surface, 0);
            const auto *placement =
                placementRef ? entity(*placementRef) : nullptr;
            const auto locationRef =
                placement && placement->type == "IFCAXIS2PLACEMENT3D"
                    ? firstRef(*placement, 0)
                    : std::nullopt;
            const auto origin =
                locationRef ? readBrepPoint(*locationRef) : std::nullopt;
            const auto readAxis =
                [&](size_t index,
                    glm::dvec3 fallback) -> std::optional<glm::dvec3> {
              const auto *value =
                  placement ? argAt(*placement, index) : nullptr;
              if (!value || value->kind == StepValue::Kind::Omitted)
                return fallback;
              const auto directionRef = firstRef(*placement, index);
              const auto *direction =
                  directionRef ? entity(*directionRef) : nullptr;
              if (!direction || direction->type != "IFCDIRECTION")
                return std::nullopt;
              const auto values = readNumberList(argAt(*direction, 0));
              if (values.size() != 3 ||
                  asList(argAt(*direction, 0)).size() != 3)
                return std::nullopt;
              const glm::dvec3 axis(values[0], values[1], values[2]);
              return glm::length(axis) > 0 ? std::optional(glm::normalize(axis))
                                           : std::nullopt;
            };
            const auto normal = readAxis(1, {0, 0, 1});
            const auto refDirection = readAxis(2, {1, 0, 0});
            if (!origin || !normal || !refDirection ||
                (firstRef(*placement, 2) &&
                 glm::length(glm::cross(*normal, *refDirection)) < 1e-10) ||
                (sameSense != "T" && sameSense != "F"))
              return faceFail("Invalid plane placement or SameSense");
            double extent = 0;
            if (loops.front().empty())
              return faceFail("Empty outer loop");
            const glm::dvec3 boundaryOrigin(loops.front().front());
            for (const auto &loop : loops)
              for (const auto &p : loop)
                extent = std::max(extent,
                                  glm::length(glm::dvec3(p) - boundaryOrigin));
            const double tolerance = std::max(1e-7 / unitScale_, extent * 1e-6);
            for (const auto &loop : loops)
              for (const auto &p : loop)
                if (std::abs(glm::dot(glm::dvec3(p) - *origin, *normal)) >
                    tolerance)
                  return faceFail("Boundary does not lie on its face plane");
            glm::dvec3 winding(0);
            const auto &outerLoop = loops.front();
            for (size_t i = 0; i < outerLoop.size(); ++i)
              winding +=
                  glm::cross(glm::dvec3(outerLoop[i]) - boundaryOrigin,
                             glm::dvec3(outerLoop[(i + 1) % outerLoop.size()]) -
                                 boundaryOrigin);
            if (glm::dot(winding, *normal) * (sameSense == "T" ? 1 : -1) <= 0)
              return faceFail(
                  "Face SameSense conflicts with its oriented boundary");
          }
        }
        if (!triangles)
          triangles = triangulatePlanarLoops(std::move(loops));
        if (!triangles || !appendFace(faceRef, *triangles))
          return faceFail("Invalid face loops or excessive triangulation");
      }
      // Shell surface models share the B-rep face and trim rules but do
      // not enclose a volume. Never feed their triangles to a solid cutter.
      if (surfaceModel)
        continue;
      for (const auto &[edge, use] : edgeUses)
        if (use.first != 2 || use.second != 0)
          return fail("Shell edge #" + std::to_string(edge) +
                      " must be used twice in opposite directions");
      // Validate in temporary buffers. No invalid shell or later void can leave
      // partial draw ranges, and exact welding also detects missing seam edges.
      manifold::MeshGL64 mesh;
      std::map<std::array<float, 3>, uint32_t> vertices;
      const glm::dvec3 origin(shellTriangles.front().positions.front());
      double signedVolume = 0;
      for (const auto &triangle : shellTriangles) {
        auto positions = triangle.positions;
        const auto cross =
            glm::cross(glm::dvec3(positions[1]) - glm::dvec3(positions[0]),
                       glm::dvec3(positions[2]) - glm::dvec3(positions[0]));
        if (!(glm::dot(cross, cross) > 0))
          return fail("Collapsed or non-finite B-rep triangle");
        signedVolume += glm::dot(glm::dvec3(positions[0]) - origin, cross) / 6;
        if (shellIndex != 0)
          std::swap(positions[1], positions[2]);
        for (const auto &p : positions) {
          if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            return fail("B-rep coordinates exceed the renderer range");
          const auto [it, inserted] = vertices.try_emplace(
              {p.x, p.y, p.z}, static_cast<uint32_t>(vertices.size()));
          if (inserted)
            mesh.vertProperties.insert(mesh.vertProperties.end(),
                                       {double(p.x), double(p.y), double(p.z)});
          mesh.triVerts.push_back(it->second);
        }
      }
      // Some exporters wind every face of a plain outer shell inwards.
      // Reverse the entire candidate in both buffers before validating it.
      // This preserves shared edges and styles and cannot close an open seam
      // or resolve a conflict between two adjacent faces.
      const bool reverseOuter = recovery_ == SurfaceRecovery::Display &&
                                !advanced && !hasVoids && signedVolume < 0;
      if (reverseOuter) {
        for (size_t i = 0; i < mesh.triVerts.size(); i += 3)
          std::swap(mesh.triVerts[i + 1], mesh.triVerts[i + 2]);
        for (auto &[_, group] : groups) {
          for (auto &triangle : group.triangles) {
            std::swap(triangle.positions[1], triangle.positions[2]);
            std::swap(triangle.sourceVertexIds[1], triangle.sourceVertexIds[2]);
            // Plain planar faces derive their normals from the final winding.
            triangle.normals.reset();
          }
        }
        signedVolume = -signedVolume;
      }
      if (!std::isfinite(signedVolume) ||
          (shellIndex == 0 ? signedVolume <= 0 : signedVolume >= 0))
        return fail("Shell #" + std::to_string(shellRef) +
                    " has incorrect outer/void orientation or zero volume");
      manifold::Manifold solid(mesh);
      if (!advanced && !hasVoids &&
          solid.Status() != manifold::Manifold::Error::NoError &&
          stitchFacetedShell(groups, mesh, vertices, precision)) {
        // Validate the same welded positions, winding and connectivity that
        // the renderer and any subsequent Boolean operation will consume.
        solid = manifold::Manifold(mesh);
        if (!(solid.Volume() > 0))
          return fail("Shell #" + std::to_string(shellRef) +
                      " has incorrect orientation or zero volume after stitching");
      }
      if (solid.Status() != manifold::Manifold::Error::NoError ||
          solid.IsEmpty() || (reverseOuter && !(solid.Volume() > 0)) ||
          solid.Decompose().size() != 1)
        return fail("Shell #" + std::to_string(shellRef) +
                    " is not a connected closed manifold");
      solids.push_back(std::move(solid));
    }
    if (hasVoids) {
      const auto box = solids.front().BoundingBox();
      const auto size = box.max - box.min;
      const double extent = std::max({size.x, size.y, size.z});
      const double clearance = std::max(1e-7 / unitScale_, extent * 1e-7);
      const double margin = std::max(extent * .1, clearance * 4);
      const auto exterior =
          manifold::Manifold::Cube(size + manifold::vec3(margin * 2))
              .Translate(box.min - manifold::vec3(margin))
              .Boolean(solids.front(), manifold::OpType::Subtract);
      if (exterior.Status() != manifold::Manifold::Error::NoError)
        return fail("B-rep enclosure validation failed");
      for (size_t i = 1; i < solids.size(); ++i) {
        const auto outside =
            solids[i].Boolean(solids.front(), manifold::OpType::Subtract);
        if (outside.Status() != manifold::Manifold::Error::NoError ||
            !outside.IsEmpty() ||
            solids[i].MinGap(exterior, clearance * 2) <= clearance)
          return fail("Void shell #" + std::to_string(shells[i]) +
                      " must be strictly enclosed by the outer shell");
        for (size_t j = 1; j < i; ++j)
          if (solids[i].MinGap(solids[j], clearance * 2) <= clearance)
            return fail(
                "Void shells must be disjoint and cannot contain one another");
      }
    }
    if (explicitCurveRecovery)
      faceBasedSurfaceErrors_[item.id] =
          "Missing associated geometry. Retained display surfaces using explicit 3D edges.";
    return appendStyledFaceGroups(groups, surfaceModel || explicitCurveRecovery);
  }

  static bool validMeshTriangle(const TriangleVertices &triangle) {
    for (const auto &p : triangle.positions)
      if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
        return false;
    const auto cross = glm::cross(glm::dvec3(triangle.positions[1]) -
                                      glm::dvec3(triangle.positions[0]),
                                  glm::dvec3(triangle.positions[2]) -
                                      glm::dvec3(triangle.positions[0]));
    return glm::dot(cross, cross) > 0;
  }

  std::optional<MeshGroup>
  appendTriangleMesh(std::span<const TriangleVertices> triangles,
                     glm::vec4 color,
                     std::optional<glm::vec3> sharedApex = std::nullopt,
                     std::unordered_map<uint32_t, uint32_t> *sourceVertexMap = nullptr) {
    if (triangles.empty()) {
      return std::nullopt;
    }

    // Validate before mutating buffers: finite STEP doubles may still overflow
    // float vertices after placement/extrusion, or collapse a tiny triangle.
    if (!std::ranges::all_of(triangles, validMeshTriangle))
      return std::nullopt;

    const uint32_t firstIndex = static_cast<uint32_t>(model_.indices.size());
    glm::vec3 minBounds(std::numeric_limits<float>::max());
    glm::vec3 maxBounds(std::numeric_limits<float>::lowest());
    std::optional<uint32_t> apexIndex;

    for (const auto &triangle : triangles) {
      const auto &positions = triangle.positions;
      const glm::vec3 normal =
          safeNormal(positions[0], positions[1], positions[2]);
      for (size_t i = 0; i < 3; ++i) {
        const bool atApex = sharedApex && positions[i] == *sharedApex;
        if (atApex && apexIndex) {
          model_.indices.push_back(*apexIndex);
          continue;
        }
        const auto index = static_cast<uint32_t>(model_.vertices.size());
        if (atApex)
          apexIndex = index;
        const auto n = triangle.normals ? (*triangle.normals)[i] : normal;
        const auto tangent = safeTangent(positions[0], positions[1], n);
        model_.vertices.push_back(makeVertex(positions[i], n, tangent));
        model_.indices.push_back(index);
        if (sourceVertexMap && triangle.sourceVertexIds[i] != 0) {
          const auto [representative, first] =
              sourceVertexMap->try_emplace(triangle.sourceVertexIds[i], index);
          if (!first) {
            if (index >= model_.topologyVertexIds.size())
              model_.topologyVertexIds.resize(size_t(index) + 1,
                                              std::numeric_limits<uint32_t>::max());
            model_.topologyVertexIds[index] = representative->second;
          }
        }
      }

      for (const auto &position : positions) {
        minBounds = glm::min(minBounds, position);
        maxBounds = glm::max(maxBounds, position);
      }
    }

    const uint32_t indexCount =
        static_cast<uint32_t>(model_.indices.size()) - firstIndex;
    if (indexCount == 0u) {
      return std::nullopt;
    }

    const glm::vec3 center = (minBounds + maxBounds) * 0.5f;
    float radius = 0.0f;
    for (const auto &triangle : triangles) {
      for (const auto &position : triangle.positions) {
        radius = std::max(radius, glm::length(position - center));
      }
    }

    const uint32_t meshId = nextMeshId_++;
    model_.meshRanges.push_back(
        {meshId, firstIndex, indexCount, center, radius});
    return MeshGroup{meshId, sanitizeColor(color)};
  }

  std::vector<MeshGroup> appendFaceSetGeometry(const Entity &faceSet) {
    const auto pointsRef = firstRef(faceSet, 0);
    if (!pointsRef.has_value()) {
      return {};
    }
    const bool terrain = faceSet.type == "IFCTRIANGULATEDIRREGULARNETWORK";
    glm::vec3 origin(0.f);
    const auto points = readPointList3D(*pointsRef, terrain ? &origin : nullptr);
    if (points.empty()) {
      return {};
    }
    const auto faces = asList(argAt(faceSet, 3));
    const auto *indexArg = argAt(faceSet, 4);
    const auto indexRows = asList(indexArg);
    // Early IFC4 exports used triples of NormalIndex here. Modern PnIndex
    // is a flat list remapping coordinates, not a per-face normal table.
    const bool normalIndex = !terrain && !indexRows.empty() &&
                             indexRows.front().kind == StepValue::Kind::List;
    const bool hasPnIndex = !normalIndex && indexArg && indexArg->kind == StepValue::Kind::List;
    const auto pnIndex = readPositiveIndexList(hasPnIndex ? indexArg : nullptr);
    if (hasPnIndex && pnIndex.size() != indexRows.size())
      return {};
    std::vector<glm::vec3> normals;
    if (normalIndex) {
      if (indexRows.size() != faces.size())
        return {};
      for (const auto &row : asList(argAt(faceSet, 1))) {
        const auto values = readNumberList(&row);
        if (values.size() != 3u || asList(&row).size() != 3u)
          return {};
        const glm::dvec3 n(values[0], values[1], values[2]);
        const double length = glm::length(n);
        if (!(length > 0) || !std::isfinite(length))
          return {};
        normals.emplace_back(n / length);
      }
    }

    const auto faceColorsIt = faceColorsByFaceSet_.find(faceSet.id);
    const std::vector<glm::vec4> *faceColors =
        faceColorsIt == faceColorsByFaceSet_.end() ? nullptr
                                                   : &faceColorsIt->second;
    const glm::vec4 baseColor = styleColorByItem_.contains(faceSet.id)
                                    ? styleColorByItem_.at(faceSet.id)
                                    : defaultColor();

    struct Triangle {
      std::array<uint32_t, 3> indices{};
    };
    struct Group {
      glm::vec4 color{defaultColor()};
      std::vector<Triangle> triangles{};
      std::vector<std::array<glm::vec3, 3>> cornerNormals{};
    };
    std::map<uint32_t, Group> groups;

    const auto flags = asList(argAt(faceSet, 5));
    if (terrain && flags.size() != faces.size())
      return {};
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
      const auto &faceValue = faces[faceIndex];
      auto indices = readPositiveIndexList(&faceValue);
      if (indices.size() != 3u || asList(&faceValue).size() != 3u)
        return {};
      for (auto &index : indices) {
        if (hasPnIndex) {
          if (index > pnIndex.size())
            return {};
          index = pnIndex[index - 1u];
        }
        if (index > points.size())
          return {};
      }
      if (terrain) {
        const auto flag = numberValue(&flags[faceIndex]);
        if (!flag || !std::isfinite(*flag) || std::trunc(*flag) != *flag)
          return {};
        // Negative IFC4.3 TIN flags mark invisible holes and voids. Keep
        // the original face index for indexed colours on the visible faces.
        if (*flag < 0)
          continue;
      }
      // Validate every visible face before creating any color groups.
      const auto cross =
          glm::cross(points[indices[1] - 1u] - points[indices[0] - 1u],
                     points[indices[2] - 1u] - points[indices[0] - 1u]);
      if (!std::isfinite(cross.x) || !std::isfinite(cross.y) ||
          !std::isfinite(cross.z) || glm::dot(cross, cross) <= 1e-20f)
        return {};
      const glm::vec4 color =
          faceColors != nullptr && faceIndex < faceColors->size()
              ? (*faceColors)[faceIndex]
              : baseColor;
      const uint32_t colorKey = packColor(color);
      auto &group = groups[colorKey];
      group.color = color;
      group.triangles.push_back(Triangle{{indices[0], indices[1], indices[2]}});
      if (normalIndex) {
        const auto &row = indexRows[faceIndex];
        const auto ids = readPositiveIndexList(&row);
        if (ids.size() != 3u || asList(&row).size() != 3u)
          return {};
        auto &corners = group.cornerNormals.emplace_back();
        for (size_t i = 0; i < 3u; ++i) {
          if (ids[i] > normals.size())
            return {};
          corners[i] = normals[ids[i] - 1u];
        }
      }
    }

    std::vector<MeshGroup> meshGroups;
    std::unordered_map<uint32_t, uint32_t> sourceVertexMap;
    for (const auto &[_, group] : groups) {
      if (group.triangles.empty()) {
        continue;
      }

      std::vector<TriangleVertices> triangles;
      triangles.reserve(group.triangles.size());
      for (const Triangle &triangle : group.triangles) {
        std::array<glm::vec3, 3> positions{};
        bool valid = true;
        for (size_t i = 0; i < triangle.indices.size(); ++i) {
          const uint32_t oneBasedIndex = triangle.indices[i];
          if (oneBasedIndex == 0u || oneBasedIndex > points.size()) {
            valid = false;
            break;
          }
          positions[i] = points[oneBasedIndex - 1u];
        }
        if (!valid) {
          continue;
        }
        triangles.push_back({positions, std::nullopt, triangle.indices});
        if (normalIndex)
          triangles.back().normals = group.cornerNormals[triangles.size() - 1u];
      }

      auto meshGroup = appendTriangleMesh(triangles, group.color, std::nullopt, &sourceVertexMap);
      if (!meshGroup.has_value()) {
        continue;
      }
      meshGroup->surfaceOnly = terrain;
      meshGroup->localOrigin = origin;
      meshGroups.push_back(*meshGroup);
    }

    return meshGroups;
  }

  void appendSweptSolidGeometry(const std::unordered_map<uint32_t, double> &shapePrecision) {
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *solid = entity(id);
      if (solid == nullptr) {
        continue;
      }
      std::optional<MeshGroup> group;
      if (solid->type == "IFCEXTRUDEDAREASOLID" ||
          solid->type == "IFCEXTRUDEDAREASOLIDTAPERED") {
        const auto precision = shapePrecision.find(id);
        group = appendExtrudedAreaSolidGeometry(
            *solid, precision == shapePrecision.end() ? 0. : precision->second);
      } else if (solid->type == "IFCSWEPTDISKSOLID")
        group = appendSweptDiskGeometry(*solid);
      else if (solid->type == "IFCSWEPTDISKSOLIDPOLYGONAL")
        group = appendParametricSweptDiskGeometry(*solid);
      else if (solid->type == "IFCSECTIONEDSOLIDHORIZONTAL")
        group = appendSectionedSolidGeometry(*solid);
      if (group) {
        groupsByItem_[id] = {*group};
      }
    }
  }

  std::optional<MeshGroup> appendSectionedSolidGeometry(const Entity &solid) {
    const auto fail = [&](std::string reason) -> std::optional<MeshGroup> {
      conversionErrors_[solid.id] = std::move(reason);
      return std::nullopt;
    };
    std::string error;
    const auto sections = detail::readIfcSolidSections(
        entities_, solid.id, unitScale_, projectPlaneAngleScale(), error, stop_);
    if (sections.empty())
      return fail(std::move(error));
    std::vector<TriangleVertices> triangles;
    std::vector<glm::vec3> previous;
    bool ccw = false;
    for (size_t i = 0; i < sections.size(); ++i) {
      checkCancellation();
      const auto &[frame, ring] = sections[i];
      std::vector<glm::vec3> local;
      for (auto p : ring)
        local.emplace_back(p, 0.f);
      const auto caps = triangulatePlanarLoops({local});
      if (!caps)
        return fail("Invalid or self-intersecting section profile");
      const bool positive = profileTwiceArea(local) > 0;
      if (i && positive != ccw)
        return fail("Section profiles have inconsistent winding");
      ccw = positive;
      const auto placed = [&](glm::vec3 p) {
        return glm::vec3(frame.origin + frame.y * double(p.x) +
                         frame.z * double(p.y));
      };
      if (i == 0 || i + 1 == sections.size()) {
        for (auto &cap : *caps) {
          auto corners = cap.positions;
          for (auto &p : corners)
            p = placed(p);
          appendCapTriangle(triangles, corners, glm::vec3(i ? frame.x : -frame.x));
        }
      }
      if (!ccw)
        std::ranges::reverse(local);
      for (auto &p : local)
        p = placed(p);
      if (i) {
        for (size_t k = 0; k < local.size(); ++k) {
          const auto next = (k + 1) % local.size();
          const glm::dvec3 travel = glm::dvec3(local[k]) - glm::dvec3(previous[k]);
          if (glm::dot(travel, frame.x) <= 0 ||
              glm::dot(travel, sections[i - 1].frame.x) <= 0)
            return fail("Overlapping or collapsed section stations");
          triangles.push_back({{previous[k], previous[next], local[next]}});
          triangles.push_back({{previous[k], local[next], local[k]}});
        }
      }
      previous = std::move(local);
    }

    // Validate the capped shell at renderer precision before appending any
    // mesh ranges. Reuse exactly the same topology for the drawable.
    std::map<std::array<float, 3>, uint32_t> vertices;
    uint32_t nextId = 1;
    assignSurfaceVertexIds(triangles, vertices, nextId);
    manifold::MeshGL64 mesh;
    mesh.vertProperties.resize(vertices.size() * 3);
    for (const auto &[p, id] : vertices)
      std::copy(p.begin(), p.end(), mesh.vertProperties.begin() + 3 * (id - 1));
    for (const auto &triangle : triangles) {
      if (!validMeshTriangle(triangle))
        return fail("Invalid or collapsed section triangles");
      for (auto id : triangle.sourceVertexIds)
        mesh.triVerts.push_back(id - 1);
    }
    const manifold::Manifold shell(mesh);
    if (shell.Status() != manifold::Manifold::Error::NoError ||
        !(shell.Volume() > 0) || shell.Decompose().size() != 1)
      return fail("Sectioned solid does not form a closed shell");
    const auto color = styleColorByItem_.contains(solid.id)
                           ? styleColorByItem_.at(solid.id)
                           : defaultColor();
    std::unordered_map<uint32_t, uint32_t> sourceVertexMap;
    return appendTriangleMesh(triangles, color, std::nullopt, &sourceVertexMap);
  }

  struct StraightCurve {
    glm::dvec3 origin{}, derivative{};
    std::optional<double> end;
  };

  std::optional<StraightCurve> readStraightCurve(uint32_t ref) const {
    const auto *curve = entity(ref);
    if (!curve)
      return std::nullopt;
    if (curve->type == "IFCLINE") {
      const auto pointRef = firstRef(*curve, 0),
                 vectorRef = firstRef(*curve, 1);
      const auto *point = pointRef ? entity(*pointRef) : nullptr;
      const auto *vector = vectorRef ? entity(*vectorRef) : nullptr;
      if (!point || point->type != "IFCCARTESIANPOINT" || !vector ||
          vector->type != "IFCVECTOR")
        return std::nullopt;
      const auto directionRef = firstRef(*vector, 0);
      const auto *direction = directionRef ? entity(*directionRef) : nullptr;
      const auto magnitude = numberValue(argAt(*vector, 1));
      if (!direction || direction->type != "IFCDIRECTION" || !magnitude ||
          !std::isfinite(*magnitude) || *magnitude <= 0)
        return std::nullopt;
      const auto p = readNumberList(argAt(*point, 0));
      const auto d = readNumberList(argAt(*direction, 0));
      if (p.size() != 3u || d.size() != 3u ||
          asList(argAt(*point, 0)).size() != 3u ||
          asList(argAt(*direction, 0)).size() != 3u)
        return std::nullopt;
      glm::dvec3 axis(d[0], d[1], d[2]);
      if (glm::length(axis) <= 0)
        return std::nullopt;
      return StraightCurve{
          {p[0], p[1], p[2]}, glm::normalize(axis) * *magnitude, std::nullopt};
    }
    if (curve->type != "IFCTRIMMEDCURVE")
      return std::nullopt;
    const auto basisRef = firstRef(*curve, 0);
    const auto *basisEntity = basisRef ? entity(*basisRef) : nullptr;
    // IFC bounded curves cannot themselves be trimmed. Avoid recursive cycles.
    if (!basisEntity || basisEntity->type != "IFCLINE")
      return std::nullopt;
    auto basis = readStraightCurve(*basisRef);
    if (!basis)
      return std::nullopt;
    const auto trimParameter =
        [&](const StepValue *trim) -> std::optional<double> {
      std::optional<double> parameter, pointParameter;
      const auto values = asList(trim);
      if (values.empty() || values.size() > 2u)
        return std::nullopt;
      for (const auto &value : values) {
        if (value.kind == StepValue::Kind::List &&
            value.text == "IFCPARAMETERVALUE") {
          if (parameter || value.list.size() != 1u)
            return std::nullopt;
          parameter = numberValue(&value.list.front());
          if (!parameter || !std::isfinite(*parameter))
            return std::nullopt;
        } else if (value.kind == StepValue::Kind::Ref) {
          const auto *point = entity(value.ref);
          if (!point || point->type != "IFCCARTESIANPOINT" || pointParameter)
            return std::nullopt;
          const auto p = readNumberList(argAt(*point, 0));
          if (p.size() != 3u || asList(argAt(*point, 0)).size() != 3u)
            return std::nullopt;
          const glm::dvec3 delta = glm::dvec3(p[0], p[1], p[2]) - basis->origin;
          pointParameter = glm::dot(delta, basis->derivative) /
                           glm::dot(basis->derivative, basis->derivative);
          if (glm::length(delta - basis->derivative * *pointParameter) >
              std::max(1e-8, glm::length(delta) * 1e-8))
            return std::nullopt;
        } else
          return std::nullopt;
      }
      if (parameter && pointParameter &&
          std::abs(*parameter - *pointParameter) >
              std::max(1e-8, std::abs(*parameter) * 1e-8))
        return std::nullopt;
      const auto preference = enumValue(argAt(*curve, 4)).value_or("");
      if (preference != "PARAMETER" && preference != "CARTESIAN" &&
          preference != "UNSPECIFIED")
        return std::nullopt;
      return preference == "CARTESIAN" && pointParameter ? pointParameter
             : parameter                                 ? parameter
                                                         : pointParameter;
    };
    const auto first = trimParameter(argAt(*curve, 1));
    const auto last = trimParameter(argAt(*curve, 2));
    const auto sense = enumValue(argAt(*curve, 3)).value_or("");
    if (!first || !last || *first == *last || (sense != "T" && sense != "F") ||
        ((*last > *first) != (sense == "T")))
      return std::nullopt;
    basis->origin += basis->derivative * *first;
    basis->derivative *= sense == "T" ? 1.0 : -1.0;
    basis->end = std::abs(*last - *first);
    return basis;
  }

  std::optional<MeshGroup> appendSweptDiskGeometry(const Entity &solid) {
    const auto directrixRef = firstRef(solid, 0);
    auto curve = directrixRef ? readStraightCurve(*directrixRef) : std::nullopt;
    if (!curve) {
      if (auto group = appendCurvedSweptDiskGeometry(solid))
        return group;
      return appendParametricSweptDiskGeometry(solid);
    }
    const auto radius = numberValue(argAt(solid, 1));
    if (!curve || !radius || !std::isfinite(*radius) || *radius <= 0)
      return std::nullopt;
    const auto startValue = argAt(solid, 3), endValue = argAt(solid, 4);
    if (!startValue || !endValue)
      return std::nullopt;
    const auto start = startValue->kind == StepValue::Kind::Omitted
                           ? std::optional<double>(0)
                           : numberValue(startValue);
    const auto end = endValue->kind == StepValue::Kind::Omitted
                         ? curve->end
                         : numberValue(endValue);
    if (!start || !end || !std::isfinite(*start) || !std::isfinite(*end) ||
        *end <= *start ||
        (curve->end &&
         (*start < 0 ||
          *end > *curve->end + std::max(1e-8, *curve->end * 1e-8))) ||
        (!curve->end && (startValue->kind == StepValue::Kind::Omitted ||
                         endValue->kind == StepValue::Kind::Omitted)))
      return std::nullopt;
    const auto segments = circleSegmentCount(*radius);
    if (!segments)
      return std::nullopt;
    std::vector<std::vector<glm::vec3>> loops{circleLoop(*radius, *segments)};
    const auto innerValue = argAt(solid, 2);
    if (!innerValue)
      return std::nullopt;
    if (innerValue->kind != StepValue::Kind::Omitted) {
      const auto inner = numberValue(innerValue);
      if (!inner || !std::isfinite(*inner) || *inner <= 0 || *inner >= *radius)
        return std::nullopt;
      loops.push_back(circleLoop(*inner, *segments));
      std::ranges::reverse(loops.back());
    }
    const auto caps = triangulatePlanarLoops(loops);
    if (!caps)
      return std::nullopt;
    const glm::dvec3 axis = glm::normalize(curve->derivative);
    const auto x = glm::normalize(glm::cross(
        std::abs(axis.z) < .9 ? glm::dvec3(0, 0, 1) : glm::dvec3(0, 1, 0),
        axis));
    const auto y = glm::cross(axis, x);
    const auto position = [&](const glm::vec3 &point, double parameter) {
      return glm::vec3(curve->origin + curve->derivative * parameter +
                       x * double(point.x) + y * double(point.y));
    };
    std::vector<TriangleVertices> triangles;
    for (const auto &cap : *caps) {
      std::array<glm::vec3, 3> bottom{}, top{};
      for (size_t i = 0; i < 3; ++i) {
        bottom[i] = position(cap.positions[i], *start);
        top[i] = position(cap.positions[i], *end);
      }
      appendCapTriangle(triangles, bottom, glm::vec3(-axis));
      appendCapTriangle(triangles, top, glm::vec3(axis));
    }
    for (const auto &loop : loops)
      for (size_t i = 0; i < loop.size(); ++i) {
        const auto a = position(loop[i], *start),
                   b = position(loop[(i + 1) % loop.size()], *start);
        const auto c = position(loop[(i + 1) % loop.size()], *end),
                   d = position(loop[i], *end);
        triangles.push_back({{a, b, c}});
        triangles.push_back({{a, c, d}});
      }
    return appendTriangleMesh(triangles, styleColorByItem_.contains(solid.id)
                                             ? styleColorByItem_.at(solid.id)
                                             : defaultColor());
  }

  std::optional<double> planeAngleUnitScale(uint32_t ref,
                                            size_t depth = 0) const {
    const auto *unit = entity(ref);
    if (!unit || depth > 4)
      return std::nullopt;
    if (unit->type == "IFCSIUNIT" &&
        enumValue(argAt(*unit, 1)) == "PLANEANGLEUNIT" &&
        enumValue(argAt(*unit, 3)) == "RADIAN" && argAt(*unit, 2) &&
        argAt(*unit, 2)->kind == StepValue::Kind::Omitted)
      return 1;
    if (unit->type != "IFCCONVERSIONBASEDUNIT" ||
        enumValue(argAt(*unit, 1)) != "PLANEANGLEUNIT")
      return std::nullopt;
    const auto measureRef = firstRef(*unit, 3);
    const auto *measure = measureRef ? entity(*measureRef) : nullptr;
    if (!measure || measure->type != "IFCMEASUREWITHUNIT")
      return std::nullopt;
    const auto *value = argAt(*measure, 0);
    const auto factor = numberValue(
        value && value->kind == StepValue::Kind::List && value->list.size() == 1
            ? &value->list.front()
            : value);
    const auto baseRef = firstRef(*measure, 1);
    const auto base =
        baseRef ? planeAngleUnitScale(*baseRef, depth + 1) : std::nullopt;
    if (!factor || !base || !std::isfinite(*factor) || *factor <= 0)
      return std::nullopt;
    return *factor * *base;
  }

  std::optional<double> projectPlaneAngleScale() const {
    for (uint32_t id : sortedEntityIds_) {
      checkCancellation();
      const auto *project = entity(id);
      if (project->type != "IFCPROJECT")
        continue;
      const auto assignmentRef = firstRef(*project, 8);
      const auto *assignment = assignmentRef ? entity(*assignmentRef) : nullptr;
      if (!assignment || assignment->type != "IFCUNITASSIGNMENT")
        return std::nullopt;
      for (auto unitRef : refList(argAt(*assignment, 0))) {
        const auto *unit = entity(unitRef);
        if (unit && enumValue(argAt(*unit, 1)) == "PLANEANGLEUNIT")
          return planeAngleUnitScale(unitRef);
      }
      return 1;
    }
    return 1;
  }

  struct SweepPiece {
    glm::dvec3 origin{}, u{}, v{};
    double radius = 0, startAngle = 0, angleStep = 0, end = 0;
    glm::dvec3 point(double parameter) const {
      if (radius == 0)
        return origin + u * parameter;
      const double angle = startAngle + angleStep * parameter;
      return origin + radius * (u * std::cos(angle) + v * std::sin(angle));
    }
    glm::dvec3 tangent(double parameter) const {
      if (radius == 0)
        return glm::normalize(u);
      const double angle = startAngle + angleStep * parameter;
      return glm::normalize(angleStep *
                            (-u * std::sin(angle) + v * std::cos(angle)));
    }
    void reverse() {
      if (radius == 0) {
        origin += u * end;
        u = -u;
      } else {
        startAngle += angleStep * end;
        angleStep = -angleStep;
      }
    }
  };

  std::vector<SweepPiece>
  readSweepPieces(uint32_t ref, std::unordered_set<uint32_t> &visiting,
                  ReferenceWalkBudget &budget,
                  bool profileCurve = false) const {
    if (!budget.visit(visiting.size()) || !visiting.insert(ref).second)
      return {};
    struct Guard {
      std::unordered_set<uint32_t> &s;
      uint32_t id;
      ~Guard() { s.erase(id); }
    } guard{visiting, ref};
    const auto *curve = entity(ref);
    if (!curve)
      return {};
    if (auto line = readStraightCurve(ref); line && line->end)
      return {{line->origin, line->derivative, {}, 0, 0, 0, *line->end}};
    if (curve->type == "IFCPOLYLINE" || curve->type == "IFCINDEXEDPOLYCURVE") {
      auto points = readPolylinePoints(ref);
      if (points.size() < 2)
        return {};
      std::vector<SweepPiece> pieces;
      for (size_t i = 1; i < points.size(); ++i)
        pieces.push_back({glm::dvec3(points[i - 1]),
                          glm::dvec3(points[i]) - glm::dvec3(points[i - 1]),
                          {},
                          0,
                          0,
                          0,
                          1});
      return pieces;
    }
    if (curve->type == "IFCTRIMMEDCURVE") {
      const auto basisRef = firstRef(*curve, 0);
      const auto *circle = basisRef ? entity(*basisRef) : nullptr;
      if (!circle || circle->type != "IFCCIRCLE")
        return {};
      const auto radius = numberValue(argAt(*circle, 1));
      const auto positionRef = firstRef(*circle, 0);
      const auto *position = positionRef ? entity(*positionRef) : nullptr;
      const auto angleScale = projectPlaneAngleScale();
      if (!radius || !std::isfinite(*radius) || *radius <= 0 || !position ||
          (position->type != "IFCAXIS2PLACEMENT3D" &&
           (!profileCurve || position->type != "IFCAXIS2PLACEMENT2D")) ||
          !angleScale)
        return {};
      const auto parameter =
          [](const StepValue *value) -> std::optional<double> {
        const auto list = asList(value);
        if (list.size() != 1 || list[0].text != "IFCPARAMETERVALUE" ||
            list[0].list.size() != 1)
          return std::nullopt;
        return numberValue(&list[0].list[0]);
      };
      const auto first = parameter(argAt(*curve, 1)),
                 last = parameter(argAt(*curve, 2));
      const auto sense = enumValue(argAt(*curve, 3)).value_or("");
      const auto preference = enumValue(argAt(*curve, 4)).value_or("");
      if (!first || !last || !std::isfinite(*first) || !std::isfinite(*last) ||
          (sense != "T" && sense != "F") ||
          (preference != "PARAMETER" && preference != "UNSPECIFIED"))
        return {};
      const double period = 2 * std::acos(-1.0) / *angleScale;
      double extent =
          std::fmod((sense == "T" ? *last - *first : *first - *last), period);
      if (extent < 0)
        extent += period;
      if (extent <= 1e-12 || extent >= period - 1e-12)
        return {};
      auto matrix = axis2Placement3D(*positionRef);
      if (position->type == "IFCAXIS2PLACEMENT2D") {
        const auto originRef = firstRef(*position, 0),
                   directionRef = firstRef(*position, 1);
        if (!originRef)
          return {};
        const auto origin = readPoint(*originRef, glm::vec3(0));
        const auto x = directionRef
                           ? readDirection(*directionRef, glm::vec3(1, 0, 0))
                           : glm::vec3(1, 0, 0);
        if (origin.z != 0 || x.z != 0)
          return {};
        matrix[0] = glm::vec4(x, 0);
        matrix[1] = glm::vec4(-x.y, x.x, 0, 0);
        matrix[2] = glm::vec4(0, 0, 1, 0);
        matrix[3] = glm::vec4(origin, 1);
      }
      return {{glm::dvec3(matrix[3]), glm::dvec3(matrix[0]),
               glm::dvec3(matrix[1]), *radius, *first * *angleScale,
               (sense == "T" ? 1 : -1) * *angleScale, extent}};
    }
    if (curve->type != "IFCCOMPOSITECURVE" ||
        (!profileCurve && enumValue(argAt(*curve, 1)) == "T"))
      return {};
    constexpr size_t kMaxSweepPieces = 256;
    const auto refs = asList(argAt(*curve, 0));
    if (refs.empty() || refs.size() > kMaxSweepPieces)
      return {};
    std::vector<SweepPiece> result;
    for (size_t i = 0; i < refs.size(); ++i) {
      if (refs[i].kind != StepValue::Kind::Ref) return {};
      const auto *segment = entity(refs[i].ref);
      if (!segment || segment->type != "IFCCOMPOSITECURVESEGMENT")
        return {};
      const auto transition = enumValue(argAt(*segment, 0)).value_or("");
      if (!profileCurve &&
          (i == refs.size() - 1
               ? transition != "DISCONTINUOUS"
               : (transition != "CONTINUOUS" &&
                  transition != "CONTSAMEGRADIENT" &&
                  transition != "CONTSAMEGRADIENTSAMECURVATURE")))
        return {};
      const auto same = enumValue(argAt(*segment, 1)).value_or("");
      const auto parentRef = firstRef(*segment, 2);
      auto pieces = parentRef
                        ? readSweepPieces(*parentRef, visiting, budget,
                                          profileCurve)
                        : std::vector<SweepPiece>{};
      if (pieces.empty() || pieces.size() > kMaxSweepPieces - result.size() ||
          (same != "T" && same != "F"))
        return {};
      if (same == "F") {
        std::ranges::reverse(pieces);
        for (auto &piece : pieces)
          piece.reverse();
      }
      result.insert(result.end(), pieces.begin(), pieces.end());
    }
    return result;
  }

  std::vector<glm::vec3> readProfileCurve(uint32_t ref,
                                          double samplingScale = 1) const {
    if (auto points = readPolylinePoints(ref); !points.empty())
      return points;
    std::string error;
    const auto curve = detail::readIfcCurve(entities_, ref, unitScale_,
                                            projectPlaneAngleScale(), error);
    if (!curve || curve->dimension != 2)
      return {};
    auto points = readRenderCurve(ref, error, 4097, samplingScale);
    if (points.size() < 4 ||
        glm::length(points.front() - points.back()) > 1e-5 / unitScale_)
      return {};
    points.pop_back();
    return points;
  }

  std::vector<glm::vec3>
  readRenderCurve(uint32_t ref, std::string &error, size_t limit = 65536,
                  double samplingScale = 1,
                  std::span<const uint32_t> guides = {},
                  std::span<const uint32_t> differentFrame = {},
                  glm::vec3 *localOrigin = nullptr) const {
    const auto *source = entity(ref);
    const bool scaledArcs =
        source && source->type == "IFCINDEXEDPOLYCURVE" && samplingScale != 1 &&
        std::ranges::any_of(asList(argAt(*source, 1)), [](const auto &segment) {
          return segment.text == "IFCARCINDEX";
        });
    if (source &&
        (source->type == "IFCPOLYLINE" ||
         source->type == "IFCINDEXEDPOLYCURVE") &&
        !scaledArcs) {
      auto points = readPolylinePoints(ref, PolylineUse::Drawable);
      if (points.size() > limit)
        return {};
      return points;
    }
    const auto curve = detail::readIfcCurve(entities_, ref, unitScale_,
                                            projectPlaneAngleScale(), error,
                                            guides, stop_, differentFrame);
    checkCancellation();
    if (!curve)
      return {};
    if (!curve->domain) {
      error = "Unbounded curve needs an explicit trim or curve segment extent";
      return {};
    }
    const auto samples =
        sampleCurve(*curve, curve->domain->first, curve->domain->second,
                    .001 / unitScale_ / samplingScale, limit);
    if (samples.empty()) {
      error = "Curve evaluation failed, contains an undefined tangent/surface "
              "point, or exceeds its tessellation budget";
      return {};
    }
    glm::dvec3 origin(0.0);
    if (localOrigin && model_.georeferenceMetadata.hasCoordinateOffset) {
      const auto &offset = model_.georeferenceMetadata.coordinateOffset;
      const auto &p = samples.front().point;
      if (glm::length(p - offset) < glm::length(p)) {
        origin = offset;
        *localOrigin = glm::vec3(origin);
      }
    }
    std::vector<glm::vec3> points;
    points.reserve(samples.size());
    for (const auto &sample : samples) {
      const glm::vec3 p(sample.point - origin);
      if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
        error = "Curve point exceeds renderer coordinate precision";
        return {};
      }
      points.push_back(p);
    }
    return points;
  }

  std::optional<MeshGroup>
  appendParametricSweptDiskGeometry(const Entity &solid) {
    std::string error;
    const auto directrix = firstRef(solid, 0);
    auto curve = directrix
                     ? detail::readIfcCurve(entities_, *directrix, unitScale_,
                                            projectPlaneAngleScale(), error)
                     : std::nullopt;
    const auto *sv = argAt(solid, 3), *ev = argAt(solid, 4),
               *iv = argAt(solid, 2);
    const auto radius = numberValue(argAt(solid, 1));
    const auto fail = [&](std::string reason) -> std::optional<MeshGroup> {
      conversionErrors_[solid.id] = "Swept disk directrix #" +
                                    std::to_string(directrix.value_or(0)) +
                                    ": " + reason;
      return std::nullopt;
    };
    if (!curve)
      return fail(error.empty() ? "Missing directrix" : error);
    if (!sv || !ev || !iv || !radius)
      return fail("Missing swept disk attributes");
    if (solid.type == "IFCSWEPTDISKSOLIDPOLYGONAL") {
      const auto *path = directrix ? entity(*directrix) : nullptr;
      if (!path ||
          (path->type != "IFCPOLYLINE" &&
           path->type != "IFCINDEXEDPOLYCURVE") ||
          (path->type == "IFCINDEXEDPOLYCURVE" &&
           (!argAt(*path, 1) ||
            argAt(*path, 1)->kind != StepValue::Kind::Omitted)))
        return fail(
            "Polygonal sweep requires a polyline without indexed segments");
      const auto *fv = argAt(solid, 5);
      if (!fv)
        return fail("Missing polygonal fillet attribute");
      if (fv->kind != StepValue::Kind::Omitted) {
        const auto fillet = numberValue(fv);
        if (!fillet || *fillet < *radius || !curve->domain)
          return fail(
              "Polygonal fillet radius must be at least the disk radius");
        std::vector<glm::dvec3> points;
        std::vector<double> parameters{curve->domain->first};
        parameters.insert(parameters.end(), curve->breaks.begin(),
                          curve->breaks.end());
        parameters.push_back(curve->domain->second);
        for (double t : parameters) {
          const auto p = curve->point(t);
          if (!p)
            return fail("Invalid polygonal directrix point");
          points.push_back(*p);
        }
        curve = makeFilletedPolyline(std::move(points), *fillet, error);
        if (!curve)
          return fail(error);
      }
    }
    const auto first =
        sv->kind == StepValue::Kind::Omitted
            ? (curve->domain ? std::optional(curve->domain->first)
                             : std::nullopt)
            : numberValue(sv);
    const auto last =
        ev->kind == StepValue::Kind::Omitted
            ? (curve->domain ? std::optional(curve->domain->second)
                             : std::nullopt)
            : numberValue(ev);
    const auto inner = iv->kind == StepValue::Kind::Omitted ? std::optional(0.)
                                                            : numberValue(iv);
    if (!first || !last || !inner ||
        (iv->kind != StepValue::Kind::Omitted && *inner <= 0))
      return fail("Unbounded directrix requires explicit parameters; hollow "
                  "radius must be positive");
    const auto positions = buildSweptDisk(*curve, *first, *last, *radius,
                                          *inner, .001 / unitScale_, error);
    if (positions.empty())
      return fail(error);
    std::vector<TriangleVertices> triangles;
    triangles.reserve(positions.size());
    for (const auto &p : positions)
      triangles.push_back(
          {{glm::vec3(p[0]), glm::vec3(p[1]), glm::vec3(p[2])}});
    auto group =
        appendTriangleMesh(triangles, styleColorByItem_.contains(solid.id)
                                          ? styleColorByItem_.at(solid.id)
                                          : defaultColor());
    if (!group)
      return fail("Swept disk collapses at renderer coordinate precision");
    return group;
  }

  std::optional<MeshGroup> appendCurvedSweptDiskGeometry(const Entity &solid) {
    const auto directrixRef = firstRef(solid, 0);
    std::unordered_set<uint32_t> visiting;
    ReferenceWalkBudget budget;
    auto pieces = directrixRef ? readSweepPieces(*directrixRef, visiting, budget)
                               : std::vector<SweepPiece>{};
    const auto radius = numberValue(argAt(solid, 1));
    if (pieces.empty() || !radius || !std::isfinite(*radius) || *radius <= 0)
      return std::nullopt;
    double domain = 0;
    for (size_t i = 0; i < pieces.size(); ++i) {
      const auto &piece = pieces[i];
      if (piece.radius > 0 && piece.radius <= *radius)
        return std::nullopt;
      if (i > 0 && (glm::length(pieces[i - 1].point(pieces[i - 1].end) -
                                piece.point(0)) > 1e-5 / unitScale_ ||
                    glm::dot(pieces[i - 1].tangent(pieces[i - 1].end),
                             piece.tangent(0)) < 1 - 1e-5))
        return std::nullopt;
      domain += piece.end;
    }
    const auto *sv = argAt(solid, 3), *ev = argAt(solid, 4),
               *iv = argAt(solid, 2);
    if (!sv || !ev || !iv)
      return std::nullopt;
    const auto start = sv->kind == StepValue::Kind::Omitted
                           ? std::optional<double>(0)
                           : numberValue(sv);
    const auto end = ev->kind == StepValue::Kind::Omitted
                         ? std::optional<double>(domain)
                         : numberValue(ev);
    const auto inner = iv->kind == StepValue::Kind::Omitted
                           ? std::optional<double>(0)
                           : numberValue(iv);
    if (!start || !end || !inner || !std::isfinite(*start) ||
        !std::isfinite(*end) || !std::isfinite(*inner) || *start < 0 ||
        *end <= *start || *end > domain + std::max(1e-8, domain * 1e-8) ||
        *inner < 0 || *inner >= *radius ||
        (iv->kind != StepValue::Kind::Omitted && *inner == 0))
      return std::nullopt;
    const auto crossSegments = circleSegmentCount(*radius);
    if (!crossSegments)
      return std::nullopt;
    std::vector<std::vector<glm::vec3>> loops{
        circleLoop(*radius, *crossSegments)};
    if (*inner > 0) {
      loops.push_back(circleLoop(*inner, *crossSegments));
      std::ranges::reverse(loops.back());
    }
    const auto caps = triangulatePlanarLoops(loops);
    if (!caps)
      return std::nullopt;
    struct Frame {
      glm::dvec3 point, axis, x, y;
    };
    std::vector<Frame> frames;
    double offset = 0;
    for (const auto &piece : pieces) {
      const double a = std::max(0.0, *start - offset),
                   b = std::min(piece.end, *end - offset);
      if (b > a) {
        size_t steps = 1;
        if (piece.radius > 0) {
          const auto count = circleSegmentCount(piece.radius + *radius);
          if (!count)
            return std::nullopt;
          steps = std::max(size_t(1),
                           size_t(std::ceil(*count * std::abs(piece.angleStep) *
                                            (b - a) / (2 * std::acos(-1.0)))));
        }
        for (size_t i = frames.empty() ? 0 : 1; i <= steps; ++i) {
          if (frames.size() >= 4096)
            return std::nullopt;
          const double parameter = a + (b - a) * double(i) / steps;
          const auto axis = piece.tangent(parameter),
                     point = piece.point(parameter);
          glm::dvec3 x;
          if (frames.empty())
            x = glm::normalize(glm::cross(std::abs(axis.z) < .9
                                              ? glm::dvec3(0, 0, 1)
                                              : glm::dvec3(0, 1, 0),
                                          axis));
          else {
            // Parallel transport avoids frame flips through vertical tangents.
            const auto &previous = frames.back();
            const auto rotation = glm::cross(previous.axis, axis);
            const double cosine = glm::dot(previous.axis, axis);
            if (cosine <= -1 + 1e-8)
              return std::nullopt;
            x = previous.x + glm::cross(rotation, previous.x) +
                glm::cross(rotation, glm::cross(rotation, previous.x)) /
                    (1 + cosine);
            x = glm::normalize(x - axis * glm::dot(x, axis));
          }
          frames.push_back({point, axis, x, glm::cross(axis, x)});
        }
      }
      offset += piece.end;
    }
    if (frames.size() < 2)
      return std::nullopt;
    if (glm::length(frames.front().point - frames.back().point) <=
        1e-5 / unitScale_)
      return appendParametricSweptDiskGeometry(solid);
    const auto position = [](const Frame &f, const glm::vec3 &p) {
      return glm::vec3(f.point + f.x * double(p.x) + f.y * double(p.y));
    };
    std::vector<TriangleVertices> triangles;
    for (const auto &cap : *caps) {
      std::array<glm::vec3, 3> a{}, b{};
      for (size_t i = 0; i < 3; ++i) {
        a[i] = position(frames.front(), cap.positions[i]);
        b[i] = position(frames.back(), cap.positions[i]);
      }
      appendCapTriangle(triangles, a, glm::vec3(-frames.front().axis));
      appendCapTriangle(triangles, b, glm::vec3(frames.back().axis));
    }
    for (size_t j = 1; j < frames.size(); ++j)
      for (const auto &loop : loops)
        for (size_t i = 0; i < loop.size(); ++i) {
          const auto a = position(frames[j - 1], loop[i]),
                     b = position(frames[j - 1], loop[(i + 1) % loop.size()]);
          const auto c = position(frames[j], loop[(i + 1) % loop.size()]),
                     d = position(frames[j], loop[i]);
          triangles.push_back({{a, b, c}});
          triangles.push_back({{a, c, d}});
        }
    return appendTriangleMesh(triangles, styleColorByItem_.contains(solid.id)
                                             ? styleColorByItem_.at(solid.id)
                                             : defaultColor());
  }

  static double profileTwiceArea(std::span<const glm::vec3> loop) {
    double area = 0.;
    const glm::dvec3 origin(loop.front());
    for (size_t i = 1; i + 1 < loop.size(); ++i)
      area += glm::cross(glm::dvec3(loop[i]) - origin,
                         glm::dvec3(loop[i + 1]) - origin).z;
    return area;
  }

  // Insert the reversed boundary and the oriented cap. Each directed edge
  // must occur exactly once with exactly one mate, including at a pinch.
  // This rejects a filled void, a reversed lobe or a missing thin sliver
  // even when its area is smaller than the triangulator's tolerance.
  static bool matchesProfileBoundary(const ProfileLoops &loops,
                                     std::span<const TriangleVertices> cap) {
    std::set<std::array<float, 4>> edges;
    std::map<std::array<float, 2>, std::vector<std::pair<double, bool>>> rays;
    const bool outerCcw = profileTwiceArea(loops.front()) > 0;
    for (size_t r = 0; r < loops.size(); ++r) {
      const auto &loop = loops[r];
      const bool reverse = (profileTwiceArea(loop) > 0) == ((r == 0) == outerCcw);
      for (size_t i = 0; i < loop.size(); ++i) {
        auto a = loop[i], b = loop[(i + 1) % loop.size()];
        if (reverse)
          std::swap(a, b);
        if (edges.contains({b.x, b.y, a.x, a.y}) ||
            !edges.insert({a.x, a.y, b.x, b.y}).second)
          return false;
        const auto d = glm::dvec2(b) - glm::dvec2(a);
        rays[{a.x, a.y}].emplace_back(std::atan2(d.y, d.x), true);
        rays[{b.x, b.y}].emplace_back(std::atan2(-d.y, -d.x), false);
      }
    }
    // At a contact, entering and leaving edges must alternate around the
    // point. Otherwise a lobe can double-cover another without crossing it.
    for (auto &[point, incident] : rays) {
      if (incident.size() <= 2)
        continue;
      std::ranges::sort(incident);
      for (size_t i = 0; i < incident.size(); ++i)
        if (incident[i].second == incident[(i + 1) % incident.size()].second)
          return false;
    }
    for (const auto &triangle : cap)
      for (size_t i = 0; i < 3; ++i) {
        const auto &a = triangle.positions[i];
        const auto &b = triangle.positions[(i + 1) % 3];
        if (!edges.insert({a.x, a.y, b.x, b.y}).second)
          return false;
      }
    for (auto [x, y, u, v] : edges)
      if (!edges.contains({u, v, x, y}))
        return false;
    return true;
  }

  // A rounded export can retrace the same straight run as P-A-B-P, where
  // A and B already lie on the incoming and outgoing segments at P. Remove
  // only this zero-width detour, then validate the entire profile again.
  static bool removeProfileRetrace(std::vector<glm::vec3> &loop, double tolerance) {
    if (tolerance <= 0. || loop.size() < 6)
      return false;
    const auto nearSegment = [tolerance](glm::dvec3 p, glm::dvec3 a, glm::dvec3 b) {
      const auto edge = b - a;
      const double len2 = glm::dot(edge, edge);
      if (len2 <= tolerance * tolerance)
        return false;
      const auto t = std::clamp(glm::dot(p - a, edge) / len2, 0., 1.);
      return glm::length(p - (a + t * edge)) <= tolerance;
    };
    const size_t n = loop.size();
    for (size_t i = 0; i < n; ++i) {
      if (loop[i] != loop[(i + 3) % n])
        continue;
      const auto &p = loop[i], &a = loop[(i + 1) % n], &b = loop[(i + 2) % n];
      if (!nearSegment(p, a, b) ||
          !nearSegment(a, loop[(i + n - 1) % n], p) ||
          !nearSegment(b, p, loop[(i + 4) % n]))
        continue;
      std::rotate(loop.begin(), loop.begin() + i, loop.end());
      loop.erase(loop.begin(), loop.begin() + 3);
      return true;
    }
    return false;
  }

  // Two independently sampled sections may share a full seam. A pair of
  // opposite edges with the same endpoints can be cancelled if the combined
  // outside boundary is simple. Partial overlaps and isolated contacts
  // between composite members remain invalid.
  std::vector<glm::vec3> joinedProfileBoundary(
      std::span<const ProfileRegion> regions, double tolerance) const {
    if (regions.size() != 2 || regions[0].loops.size() != 1 ||
        regions[1].loops.size() != 1)
      return {};
    const auto &a = regions[0].loops[0];
    auto b = regions[1].loops[0];
    if (a.size() * b.size() > 8'000'000)
      return {};
    if ((profileTwiceArea(a) > 0) != (profileTwiceArea(b) > 0))
      std::ranges::reverse(b);
    // Sampled endpoints can round to adjacent floats. Keep any actual
    // adjustment within the owning representation's length precision too.
    const auto same = [tolerance](glm::vec3 p, glm::vec3 q) {
      if (glm::length(glm::dvec3(p) - glm::dvec3(q)) > tolerance)
        return false;
      for (int axis = 0; axis < 3; ++axis)
        if (p[axis] != q[axis] && std::nextafter(p[axis], q[axis]) != q[axis])
          return false;
      return true;
    };
    for (size_t i = 0; i < a.size(); ++i) {
      checkCancellation();
      for (size_t j = 0; j < b.size(); ++j) {
        if (!same(a[i], b[(j + 1) % b.size()]) ||
            !same(a[(i + 1) % a.size()], b[j]))
          continue;
        std::vector<glm::vec3> joined;
        for (size_t k = 1; k <= a.size(); ++k)
          joined.push_back(a[(i + k) % a.size()]);
        for (size_t k = 2; k < b.size(); ++k)
          joined.push_back(b[(j + k) % b.size()]);
        return joined;
      }
    }
    return {};
  }

  std::optional<MeshGroup>
  appendExtrudedAreaSolidGeometry(const Entity &solid, double tolerance) {
    const auto profileRef = firstRef(solid, 0);
    if (!profileRef)
      return std::nullopt;

    const auto fail = [&](std::string error) -> std::optional<MeshGroup> {
      conversionErrors_[solid.id] = std::move(error);
      return std::nullopt;
    };
    const auto profileDescription = [&](uint32_t ref) {
      const auto *profile = entity(ref);
      return profile ? profileLabel(*profile) : "Profile #" + std::to_string(ref) + ": ";
    };
    std::string error;
    // A translated, uniformly scaled copy gives an exact correspondence
    // for every ring, including curved holes. Sample the larger end once
    // so the caps and walls share vertices at both ends.
    std::optional<detail::ProfileTransform2D> taper;
    if (solid.type == "IFCEXTRUDEDAREASOLIDTAPERED") {
      const auto endRef = firstRef(solid, 4);
      const auto *end = endRef ? entity(*endRef) : nullptr;
      if (!end || end->type != "IFCDERIVEDPROFILEDEF" ||
          enumValue(argAt(*end, 0)) != "AREA")
        return fail("Taper requires a derived end area profile");
      taper = detail::readIfcProfileTransform(entities_, *endRef, error);
      if (!taper)
        return fail(std::move(error));
      if (taper->parent != *profileRef || taper->x.x <= 0 ||
          taper->x.x != taper->y.y || taper->x.y != 0 || taper->y.x != 0)
        return fail("Taper end must be a positive uniform scale and translation of the start profile");
    }
    auto regions = readProfileRegions(*profileRef, error, 0,
                                      taper ? std::max(1., taper->maxScale) : 1.);
    if (regions.empty())
      return fail(std::move(error));

    const auto depth = numberValue(argAt(solid, 3));
    if (!depth || !std::isfinite(*depth) || *depth <= 0.0)
      return fail("Extrusion depth must be finite and positive");
    glm::mat4 placement(1.0f);
    if (const auto position = firstRef(solid, 1))
      placement = axis2Placement3D(*position);
    glm::vec3 direction(0, 0, 1);
    if (const auto ref = firstRef(solid, 2))
      direction = readDirection(*ref, direction);
    const glm::vec3 extrusion = direction * float(*depth);
    if (!std::isfinite(extrusion.x) || !std::isfinite(extrusion.y) ||
        !std::isfinite(extrusion.z) || std::abs(extrusion.z) <= 1e-7f)
      return fail("Extrusion direction and depth must produce a finite, nonzero normal component");
    const glm::vec3 capNormal = (extrusion.z < 0 ? -1.f : 1.f) * glm::vec3(placement[2]);

    std::vector<std::vector<TriangleVertices>> caps;
    std::vector<std::span<const std::vector<glm::vec3>>> boundaries;
    caps.reserve(regions.size());
    boundaries.reserve(regions.size());
    for (auto &region : regions) {
      for (auto &loop : region.loops) {
        for (const auto &point : loop)
          if (std::abs(point.z) > 1e-7f)
            return fail(profileDescription(region.sourceId) + "area boundary is outside the profile XY plane");
        if (loop.size() > 3 && glm::length(loop.front() - loop.back()) < 1e-7f)
          loop.pop_back();
      }
      const auto *source = entity(region.sourceId);
      const bool arbitrary = source && (source->type == "IFCARBITRARYCLOSEDPROFILEDEF" ||
                                        source->type == "IFCARBITRARYPROFILEDEFWITHVOIDS");
      auto cap = triangulatePlanarLoops(region.loops, arbitrary);
      if (!cap && arbitrary && region.loops.size() == 1 &&
          removeProfileRetrace(region.loops.front(), tolerance))
        cap = triangulatePlanarLoops(region.loops);
      if (!cap)
        return fail(profileDescription(region.sourceId) +
                    "could not triangulate the area; check for collapsed, intersecting or invalid outer and inner boundaries");
      caps.push_back(std::move(*cap));
      boundaries.emplace_back(region.loops);
    }
    if (regions.size() > 1 && !detail::validateIfcCompositeAreaRegions(boundaries, error, stop_)) {
      auto joined = joinedProfileBoundary(regions, tolerance);
      auto cap = triangulatePlanarLoops({joined});
      if (!cap) {
        std::string members;
        for (const auto &region : regions)
          members += " #" + std::to_string(region.sourceId);
        return fail(profileDescription(*profileRef) + error + " (area members" + members + ")");
      }
      regions.resize(1);
      regions.front().loops.front() = std::move(joined);
      caps.resize(1);
      caps.front() = std::move(*cap);
    }

    const auto placed = [&](glm::vec3 point) {
      return glm::vec3(placement * glm::vec4(point, 1));
    };
    const auto atEnd = [&](glm::vec3 point) {
      if (taper)
        point = glm::vec3(taper->origin + taper->x.x * glm::dvec2(point), 0.);
      return placed(point + extrusion);
    };
    std::vector<TriangleVertices> triangles;
    uint32_t nextRegionVertexId = 1;
    for (size_t component = 0; component < regions.size(); ++component) {
      checkCancellation();
      const size_t firstTriangle = triangles.size();
      auto &region = regions[component];
      for (const auto &cap : caps[component]) {
        std::array<glm::vec3, 3> base{}, end{};
        for (size_t i = 0; i < base.size(); ++i) {
          base[i] = placed(cap.positions[i]);
          end[i] = atEnd(cap.positions[i]);
        }
        appendCapTriangle(triangles, base, -capNormal);
        appendCapTriangle(triangles, end, capNormal);
      }
      if (!std::ranges::all_of(std::span(triangles).subspan(firstTriangle),
                               validMeshTriangle)) {
        // A rotation and translation can round three nearly collinear
        // profile points onto one line. Recut each cap in the coordinates
        // used by its walls, retaining the shared edge subdivisions.
        triangles.resize(firstTriangle);
        for (const bool top : {false, true}) {
          auto loops = region.loops;
          for (auto &loop : loops)
            for (auto &p : loop)
              p = top ? atEnd(p) : placed(p);
          const auto cap = triangulatePlanarLoops(std::move(loops));
          if (!cap)
            return fail(profileDescription(*profileRef) +
                        "extrusion cap collapsed after placement");
          for (const auto &triangle : *cap)
            appendCapTriangle(triangles, triangle.positions,
                              top ? capNormal : -capNormal);
        }
      }

      // Normalize the outer and hole side winding after all profile
      // transforms. Reversing the extrusion reverses both wall directions.
      for (size_t ring = 0; ring < region.loops.size(); ++ring) {
        auto &loop = region.loops[ring];
        const double signedArea = profileTwiceArea(loop);
        const bool exteriorCcw = extrusion.z > 0;
        if ((signedArea > 0) != ((ring == 0) == exteriorCcw))
          std::ranges::reverse(loop);
        for (size_t i = 0; i < loop.size(); ++i) {
          const size_t next = (i + 1) % loop.size();
          const auto a = placed(loop[i]), b = placed(loop[next]);
          const auto c = atEnd(loop[next]), d = atEnd(loop[i]);
          triangles.push_back({{a, b, c}});
          triangles.push_back({{a, c, d}});
        }
      }
      // Caps and walls are made from the same validated, disjoint profile
      // region. Keep their shared vertices despite different render normals.
      std::map<std::array<float, 3>, uint32_t> regionVertexIds;
      assignSurfaceVertexIds(std::span(triangles).subspan(firstTriangle),
                             regionVertexIds, nextRegionVertexId);
    }

    const glm::vec4 color = styleColorByItem_.contains(solid.id)
                                ? styleColorByItem_.at(solid.id)
                                : defaultColor();
    std::unordered_map<uint32_t, uint32_t> sourceVertexMap;
    auto group = appendTriangleMesh(triangles, color, std::nullopt, &sourceVertexMap);
    if (!group)
      return fail(profileDescription(*profileRef) + "extrusion produced nonfinite or collapsed triangles");
    if (!taper && regions.size() == 1 && regions.front().loops.size() == 1) {
      const auto &loop = regions.front().loops.front();
      if (loop.size() == 4) {
        std::array<glm::vec3, 4> bottom{}, top{};
        for (size_t i = 0; i < loop.size(); ++i) {
          bottom[i] = placed(loop[i]);
          top[i] = placed(loop[i] + extrusion);
        }
        if (auto box = makeBoxSolid(bottom, top, color))
          boxSolidsByItem_[solid.id] = *box;
      }
    }
    return group;
  }

  static void appendCapTriangle(std::vector<TriangleVertices> &triangles,
                                std::array<glm::vec3, 3> positions,
                                const glm::vec3 &expectedNormal) {
    const glm::vec3 normal =
        safeNormal(positions[0], positions[1], positions[2]);
    if (glm::dot(normal, expectedNormal) < 0.0f) {
      std::swap(positions[1], positions[2]);
    }
    triangles.push_back({positions});
  }

  std::optional<manifold::Manifold>
  solidFromGroups(std::span<const MeshGroup> groups) {
    manifold::MeshGL64 mesh;
    std::map<std::array<float, 3>, uint32_t> vertices;
    for (const auto &group : groups) {
      checkCancellation();
      if (!canUseAsSolid(group))
        return std::nullopt;
      const auto range = std::ranges::find(model_.meshRanges, group.meshId,
                                           &dotbim::MeshRange::meshId);
      if (range == model_.meshRanges.end())
        return std::nullopt;
      const uint32_t original = manifold::Manifold::ReserveIDs(1);
      solidColors_[original] = group.color;
      mesh.runIndex.push_back(static_cast<uint32_t>(mesh.triVerts.size()));
      mesh.runOriginalID.push_back(original);
      for (size_t i = range->firstIndex;
           i < size_t(range->firstIndex) + range->indexCount; ++i) {
        if ((i & 4095u) == 0)
          checkCancellation();
        const auto &p = model_.vertices[model_.indices[i]].position;
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
          return std::nullopt;
        const std::array<float, 3> key{p.x, p.y, p.z};
        const auto [it, inserted] =
            vertices.try_emplace(key, static_cast<uint32_t>(vertices.size()));
        if (inserted)
          mesh.vertProperties.insert(mesh.vertProperties.end(),
                                     {double(p.x), double(p.y), double(p.z)});
        mesh.triVerts.push_back(it->second);
      }
    }
    if (mesh.triVerts.empty())
      return std::nullopt;
    mesh.runIndex.push_back(static_cast<uint32_t>(mesh.triVerts.size()));
    manifold::Manifold solid(mesh);
    if (solid.Status() != manifold::Manifold::Error::NoError)
      return std::nullopt;
    return solid;
  }

  bool validBoundingBox(const Entity *box) const {
    if (!box || box->type != "IFCBOUNDINGBOX" || box->args.list.size() != 4)
      return false;
    const auto cornerRef = refValue(argAt(*box, 0));
    const auto *corner = cornerRef ? entity(*cornerRef) : nullptr;
    if (!corner || corner->type != "IFCCARTESIANPOINT")
      return false;
    const auto coords = asList(argAt(*corner, 0));
    if (coords.size() != 3)
      return false;
    for (size_t axis = 0; axis < 3; ++axis) {
      const auto coordinate = numberValue(&coords[axis]);
      const auto extent = numberValue(argAt(*box, axis + 1));
      if (!coordinate || !std::isfinite(*coordinate) ||
          !extent || !std::isfinite(*extent) || *extent <= 0)
        return false;
    }
    return true;
  }

  std::optional<manifold::Manifold> evaluateSolid(uint32_t ref) {
    if (const auto cached = solidCache_.find(ref); cached != solidCache_.end())
      return cached->second;
    if (solidErrors_.contains(ref))
      return std::nullopt;

    // A clipped wall may have hundreds of successive half-space cuts. Walk
    // dependencies on the heap, preserving operand order and shared results.
    std::vector<uint32_t> pending{ref};
    std::unordered_set<uint32_t> visiting{ref};
    while (!pending.empty()) {
      checkCancellation();
      const auto current = pending.back();
      if (const auto operand = evaluateSolidNode(current)) {
        if (const auto failure = solidErrors_.find(*operand);
            failure != solidErrors_.end()) {
          // Share the original diagnostic, even for arbitrarily deep DAGs.
          solidErrors_.emplace(current, failure->second);
        } else if (visiting.insert(*operand).second) {
          pending.push_back(*operand);
          continue;
        } else {
          solidErrors_.emplace(current, std::make_shared<const std::string>(
              "Cyclic Boolean operand #" + std::to_string(*operand)));
        }
      }
      visiting.erase(current);
      pending.pop_back();
    }
    if (const auto cached = solidCache_.find(ref); cached != solidCache_.end())
      return cached->second;
    return std::nullopt;
  }

  static bool isCsgPrimitive(std::string_view type) {
    return type == "IFCBLOCK" || type == "IFCRIGHTCIRCULARCONE" ||
           type == "IFCRIGHTCIRCULARCYLINDER" || type == "IFCSPHERE";
  }

  std::optional<manifold::Manifold> csgPrimitive(const Entity &item) const {
    const auto position = firstRef(item, 0);
    const auto *axis = position ? entity(*position) : nullptr;
    if (!axis || axis->type != "IFCAXIS2PLACEMENT3D")
      return std::nullopt;
    const auto frame = semanticAxisPlacement(*position);
    const size_t count = item.type == "IFCBLOCK" ? 3u : item.type == "IFCSPHERE" ? 1u : 2u;
    if (!frame || item.args.list.size() != count + 1)
      return std::nullopt;
    std::array<double, 3> sizes{};
    for (size_t i = 0; i < count; ++i) {
      const auto size = numberValue(argAt(item, i + 1));
      if (!size || !std::isfinite(*size) || *size <= 0)
        return std::nullopt;
      sizes[i] = *size;
    }

    // Blocks start at the placement origin. The axial primitives start at
    // the centre of their base and extend along the local positive Z axis.
    manifold::Manifold solid;
    if (item.type == "IFCBLOCK")
      solid = manifold::Manifold::Cube({sizes[0], sizes[1], sizes[2]});
    else if (item.type == "IFCSPHERE")
      solid = manifold::Manifold::Sphere(sizes[0], 64);
    else
      solid = manifold::Manifold::Cylinder(
          sizes[0], sizes[1], item.type == "IFCRIGHTCIRCULARCONE" ? 0. : sizes[1], 64);
    const auto column = [&](int i) {
      const auto &p = (*frame)[i];
      return manifold::vec3(p.x, p.y, p.z);
    };
    return solid.Transform(manifold::mat3x4(
        manifold::mat3(column(0), column(1), column(2)), column(3)));
  }

  // Return the next dependency without a solid, or finish this node by
  // caching its solid or failure.
  std::optional<uint32_t> evaluateSolidNode(uint32_t ref) {
    const auto fail = [&](std::string reason) -> std::optional<uint32_t> {
      solidErrors_.emplace(ref,
                           std::make_shared<const std::string>(std::move(reason)));
      return std::nullopt;
    };
    const auto *item = entity(ref);
    if (!item)
      return fail("Missing solid operand #" + std::to_string(ref));
    if (item->type == "IFCCSGSOLID" || isCsgPrimitive(item->type)) {
      std::optional<manifold::Manifold> result;
      if (item->type == "IFCCSGSOLID") {
        const auto root = firstRef(*item, 0);
        const auto *node = root ? entity(*root) : nullptr;
        if (!node || (!isCsgPrimitive(node->type) &&
                      node->type != "IFCBOOLEANRESULT" &&
                      node->type != "IFCBOOLEANCLIPPINGRESULT"))
          return fail("Missing or invalid CSG tree root");
        const auto found = solidCache_.find(*root);
        if (found == solidCache_.end())
          return root;
        result = found->second;
      } else {
        result = csgPrimitive(*item);
      }
      if (!result || result->Status() != manifold::Manifold::Error::NoError)
        return fail("Invalid CSG solid #" + std::to_string(ref));
      if (styleColorByItem_.contains(ref)) {
        *result = result->AsOriginal();
        solidColors_[static_cast<uint32_t>(result->OriginalID())] =
            styleColorByItem_.at(ref);
      }
      solidCache_.emplace(ref, *result);
      return std::nullopt;
    }
    if (item->type == "IFCFACEBASEDSURFACEMODEL" ||
        item->type == "IFCSHELLBASEDSURFACEMODEL" ||
        item->type == "IFCTRIANGULATEDIRREGULARNETWORK")
      return fail("Surface model cannot be used as a solid operand #" +
                  std::to_string(ref));
    if (item->type != "IFCBOOLEANRESULT" &&
        item->type != "IFCBOOLEANCLIPPINGRESULT") {
      const auto groups = groupsByItem_.find(ref);
      if (groups == groupsByItem_.end())
        return fail("Unsupported or invalid solid operand " + item->type +
                    " #" + std::to_string(ref));
      auto result = solidFromGroups(groups->second);
      if (!result)
        return fail(
            "Solid operand is not a closed, consistently oriented manifold: " +
            item->type + " #" + std::to_string(ref));
      solidCache_.emplace(ref, *result);
      return std::nullopt;
    }
    const auto operation = enumValue(argAt(*item, 0)).value_or("");
    if (operation != "UNION" && operation != "DIFFERENCE" &&
        operation != "INTERSECTION")
      return fail("Invalid Boolean operator");
    if (item->type == "IFCBOOLEANCLIPPINGRESULT" && operation != "DIFFERENCE")
      return fail("Clipping requires DIFFERENCE");
    const auto first = firstRef(*item, 1), second = firstRef(*item, 2);
    if (!first || !second)
      return fail("Missing Boolean operand reference");
    const auto left = solidCache_.find(*first);
    if (left == solidCache_.end())
      return first;
    const auto *a = &left->second;
    const auto *bEntity = entity(*second);
    std::optional<manifold::Manifold> result;
    if (bEntity && (bEntity->type == "IFCHALFSPACESOLID" ||
                    bEntity->type == "IFCBOXEDHALFSPACE" ||
                    bEntity->type == "IFCPOLYGONALBOUNDEDHALFSPACE")) {
      if (operation == "UNION")
        return fail("Union with an unbounded half-space has no bounded mesh");
      const auto planeRef = firstRef(*bEntity, 0);
      const auto *plane = planeRef ? entity(*planeRef) : nullptr;
      const auto positionRef = plane ? firstRef(*plane, 0) : std::nullopt;
      const auto *position = positionRef ? entity(*positionRef) : nullptr;
      const auto flag = enumValue(argAt(*bEntity, 1)).value_or("");
      const auto validPlacement = [&](const Entity *axis) {
        if (!axis || axis->type != "IFCAXIS2PLACEMENT3D")
          return false;
        const auto locationRef = firstRef(*axis, 0);
        const auto *location = locationRef ? entity(*locationRef) : nullptr;
        if (!location || location->type != "IFCCARTESIANPOINT" ||
            asList(argAt(*location, 0)).size() != 3 ||
            readNumberList(argAt(*location, 0)).size() != 3)
          return false;
        std::vector<glm::dvec3> directions;
        for (size_t attribute : {1u, 2u}) {
          const auto *value = argAt(*axis, attribute);
          if (!value)
            return false;
          if (value->kind == StepValue::Kind::Omitted)
            continue;
          const auto ref = firstRef(*axis, attribute);
          const auto *direction = ref ? entity(*ref) : nullptr;
          const auto d = direction ? readNumberList(argAt(*direction, 0))
                                   : std::vector<double>{};
          if (!direction || direction->type != "IFCDIRECTION" ||
              d.size() != 3 || asList(argAt(*direction, 0)).size() != 3)
            return false;
          const glm::dvec3 vector(d[0], d[1], d[2]);
          if (glm::length(vector) <= 1e-15)
            return false;
          directions.push_back(glm::normalize(vector));
        }
        return directions.size() < 2 ||
               glm::length(glm::cross(directions[0], directions[1])) > 1e-12;
      };
      if (!plane || plane->type != "IFCPLANE" || !position ||
          !validPlacement(position) || (flag != "T" && flag != "F"))
        return fail("Unsupported or invalid half-space plane #" +
                    std::to_string(*second));
      const auto placement = axis2Placement3D(*positionRef);
      glm::dvec3 normal(placement[2]), point(placement[3]);
      if (!std::isfinite(glm::length(normal)) || glm::length(normal) <= 1e-12 ||
          !std::isfinite(point.x) || !std::isfinite(point.y) ||
          !std::isfinite(point.z))
        return fail("Nonfinite half-space placement");
      normal = glm::normalize(normal);
      if (bEntity->type == "IFCBOXEDHALFSPACE") {
        const auto enclosureRef = firstRef(*bEntity, 2);
        const auto *box = enclosureRef ? entity(*enclosureRef) : nullptr;
        if (!validBoundingBox(box))
          return fail("Invalid boxed half-space enclosure");
        // Enclosure is a search hint, not an extra clipping boundary.
      }
      if (bEntity->type == "IFCPOLYGONALBOUNDEDHALFSPACE") {
        const auto boundaryPlacementRef = firstRef(*bEntity, 2),
                   boundaryRef = firstRef(*bEntity, 3);
        const auto *boundaryPlacement =
            boundaryPlacementRef ? entity(*boundaryPlacementRef) : nullptr;
        if (!validPlacement(boundaryPlacement) || !boundaryRef)
          return fail("Invalid polygonal half-space boundary placement");
        const auto boundaryMatrix = axis2Placement3D(*boundaryPlacementRef);
        const glm::dvec3 x(boundaryMatrix[0]), y(boundaryMatrix[1]),
            z(boundaryMatrix[2]), origin(boundaryMatrix[3]);
        if (!std::isfinite(glm::dot(normal, z)) ||
            std::abs(glm::dot(normal, z)) <= 1e-10)
          return fail(
              "Polygonal half-space plane is parallel to its extrusion axis");
        std::string error;
        auto boundary =
            detail::readIfcCurve(entities_, *boundaryRef, unitScale_,
                                 projectPlaneAngleScale(), error);
        if (!boundary || boundary->dimension != 2 || !boundary->domain)
          return fail("Invalid polygonal half-space boundary: " + error);
        auto samples =
            sampleCurve(*boundary, boundary->domain->first,
                        boundary->domain->second, .001 / unitScale_, 4097);
        if (samples.size() < 4 ||
            glm::length(samples.front().point - samples.back().point) >
                1e-5 / unitScale_)
          return fail("Polygonal half-space boundary must be closed within its "
                      "sample budget");
        samples.pop_back();
        std::vector<glm::vec3> loop;
        manifold::SimplePolygon polygon;
        for (const auto &sample : samples) {
          loop.emplace_back(sample.point);
          polygon.push_back({sample.point.x, sample.point.y});
        }
        const auto boundaryTriangles = triangulatePlanarLoops({loop});
        if (!boundaryTriangles || boundaryTriangles->empty())
          return fail("Invalid polygonal half-space boundary topology");
        double area = 0;
        for (size_t i = 0; i < polygon.size(); ++i) {
          const auto &p = polygon[i], &q = polygon[(i + 1) % polygon.size()];
          area += p.x * q.y - p.y * q.x;
        }
        if (area < 0)
          std::ranges::reverse(polygon);
        if (a->IsEmpty()) {
          result = *a;
        } else {
          const auto bounds = a->BoundingBox();
          double low = std::numeric_limits<double>::infinity(), high = -low;
          for (size_t corner = 0; corner < 8; ++corner) {
            glm::dvec3 p;
            for (size_t axis = 0; axis < 3; ++axis)
              p[axis] =
                  (corner & (1u << axis)) ? bounds.max[axis] : bounds.min[axis];
            const double station = glm::dot(p - origin, z);
            low = std::min(low, station);
            high = std::max(high, station);
          }
          const double margin = std::max(.001 / unitScale_, (high - low) * .1);
          low -= margin;
          high += margin;
          if (!std::isfinite(low) || !std::isfinite(high) || low >= high)
            return fail("Polygonal half-space extrusion extent is invalid");
          auto cutter = manifold::Manifold::Extrude({polygon}, high - low);
          const auto vector = [](glm::dvec3 p) {
            return manifold::vec3(p.x, p.y, p.z);
          };
          cutter = cutter.Transform(
              manifold::mat3x4(manifold::mat3(vector(x), vector(y), vector(z)),
                               vector(origin + z * low)));
          const glm::dvec3 materialNormal = normal * (flag == "F" ? 1. : -1.);
          cutter = cutter.TrimByPlane(vector(materialNormal),
                                      glm::dot(materialNormal, point));
          if (cutter.Status() != manifold::Manifold::Error::NoError)
            return fail("Boolean kernel rejected the polygonal half-space");
          result = a->Boolean(cutter, operation == "DIFFERENCE"
                                          ? manifold::OpType::Subtract
                                          : manifold::OpType::Intersect);
        }
      } else {
        // IFC TRUE puts material opposite the plane normal. TrimByPlane keeps
        // the positive side; DIFFERENCE keeps the complement of the half-space.
        const double sign =
            ((flag == "F") == (operation == "INTERSECTION")) ? 1.0 : -1.0;
        normal *= sign;
        result = a->TrimByPlane({normal.x, normal.y, normal.z},
                                glm::dot(normal, point));
      }
      const auto inputMesh = a->GetMeshGL64();
      const auto color =
          !inputMesh.runOriginalID.empty() &&
                  solidColors_.contains(inputMesh.runOriginalID.front())
              ? solidColors_.at(inputMesh.runOriginalID.front())
              : defaultColor();
      for (auto original : result->GetMeshGL64().runOriginalID)
        solidColors_.try_emplace(original, color);
    } else {
      const auto right = solidCache_.find(*second);
      if (right == solidCache_.end())
        return second;
      const auto op = operation == "UNION"        ? manifold::OpType::Add
                      : operation == "DIFFERENCE" ? manifold::OpType::Subtract
                                                  : manifold::OpType::Intersect;
      result = a->Boolean(right->second, op);
    }
    if (result->Status() != manifold::Manifold::Error::NoError)
      return fail("Boolean kernel rejected the result");
    if (styleColorByItem_.contains(ref)) {
      *result = result->AsOriginal();
      solidColors_[static_cast<uint32_t>(result->OriginalID())] =
          styleColorByItem_.at(ref);
    }
    solidCache_.emplace(ref, *result);
    return std::nullopt;
  }

  double displayCutTolerance(uint32_t item) const {
    // At most a tenth of the tightest declared precision, capped at 10 µm
    // by shapePrecisions(). No declared precision or strict import means
    // no near-coincident face cancellation.
    const auto found = displayPrecisions_.find(item);
    return found == displayPrecisions_.end() ? 0. : found->second * .1;
  }

  std::vector<MeshGroup>
  appendSolidMesh(const manifold::Manifold &solid, double tolerance,
                  std::optional<glm::vec4> overrideColor = std::nullopt,
                  const std::unordered_set<uint32_t> *cutOrigins = nullptr,
                  std::optional<glm::vec4> cutColor = std::nullopt) {
    checkCancellation();
    const auto mesh = solid.GetMeshGL64();
    checkCancellation();
    const detail::IfcBooleanDisplay display(mesh, tolerance, stop_);
    std::map<uint32_t, std::pair<glm::vec4, std::vector<TriangleVertices>>>
        groups;
    for (size_t run = 0; run < mesh.runOriginalID.size(); ++run) {
      checkCancellation();
      const auto original = mesh.runOriginalID[run];
      const auto color = overrideColor.value_or(
          cutOrigins && cutOrigins->contains(original) && cutColor ? *cutColor
          : solidColors_.contains(original) ? solidColors_.at(original)
                                            : defaultColor());
      auto &group = groups[packColor(color)];
      group.first = color;
      for (size_t i = mesh.runIndex[run]; i < mesh.runIndex[run + 1]; i += 3) {
        if ((i - mesh.runIndex[run]) % 3072u == 0u)
          checkCancellation();
        display.emit(i, original, [&](const auto &points) {
          TriangleVertices triangle;
          triangle.positions = {points[0], points[1], points[2]};
          // A sliver that collapses to a line at renderer float precision
          // has no drawable surface.
          const auto &p = triangle.positions;
          const auto cross = glm::cross(glm::dvec3(p[1]) - glm::dvec3(p[0]),
                                        glm::dvec3(p[2]) - glm::dvec3(p[0]));
          if (glm::dot(cross, cross) > 0)
            group.second.push_back(triangle);
        });
      }
    }
    std::vector<MeshGroup> result;
    for (const auto &[_, group] : groups)
      if (auto meshGroup = appendTriangleMesh(group.second, group.first))
        result.push_back(*meshGroup);
    return result;
  }

  static bool hasPositiveSpan(const BoxSolid &box) {
    for (AxisIndex axis = 0; axis < 3; ++axis) {
      if (box.maxBounds[axis] - box.minBounds[axis] <= 1.0e-4f) {
        return false;
      }
    }
    return true;
  }

  static std::optional<BoxSolid> makeBoxSolid(std::span<const glm::vec3> bottom,
                                              std::span<const glm::vec3> top,
                                              glm::vec4 color) {
    if (bottom.size() != 4u || top.size() != 4u) {
      return std::nullopt;
    }

    BoxSolid box{};
    box.minBounds = glm::vec3(std::numeric_limits<float>::max());
    box.maxBounds = glm::vec3(std::numeric_limits<float>::lowest());
    box.color = sanitizeColor(color);

    for (const auto points : {bottom, top}) {
      for (const auto &point : points) {
        for (AxisIndex axis = 0; axis < 3; ++axis) {
          if (!std::isfinite(point[axis])) {
            return std::nullopt;
          }
        }
        box.minBounds = glm::min(box.minBounds, point);
        box.maxBounds = glm::max(box.maxBounds, point);
      }
    }
    if (!hasPositiveSpan(box)) {
      return std::nullopt;
    }

    std::array<bool, 8> seenCorners{};
    for (const auto points : {bottom, top}) {
      for (const auto &point : points) {
        uint32_t cornerMask = 0;
        for (AxisIndex axis = 0; axis < 3; ++axis) {
          const float toMin = std::abs(point[axis] - box.minBounds[axis]);
          const float toMax = std::abs(point[axis] - box.maxBounds[axis]);
          if (toMin <= 1.0e-4f) {
            continue;
          }
          if (toMax <= 1.0e-4f) {
            cornerMask |= (1u << static_cast<uint32_t>(axis));
            continue;
          }
          return std::nullopt;
        }
        seenCorners[cornerMask] = true;
      }
    }

    if (!std::ranges::all_of(seenCorners, [](bool seen) { return seen; })) {
      return std::nullopt;
    }
    return box;
  }

  static std::array<glm::vec3, 8> boxCorners(const BoxSolid &box) {
    std::array<glm::vec3, 8> corners{};
    for (uint32_t mask = 0; mask < 8u; ++mask) {
      glm::vec3 corner{};
      for (AxisIndex axis = 0; axis < 3; ++axis) {
        const uint32_t axisBit = 1u << static_cast<uint32_t>(axis);
        corner[axis] =
            (mask & axisBit) != 0u ? box.maxBounds[axis] : box.minBounds[axis];
      }
      corners[mask] = corner;
    }
    return corners;
  }

  static BoxSolid transformBox(const BoxSolid &box,
                               const glm::mat4 &transform) {
    BoxSolid result{};
    result.minBounds = glm::vec3(std::numeric_limits<float>::max());
    result.maxBounds = glm::vec3(std::numeric_limits<float>::lowest());
    result.color = box.color;
    for (const auto &corner : boxCorners(box)) {
      const glm::vec3 transformed =
          glm::vec3(transform * glm::vec4(corner, 1.0f));
      result.minBounds = glm::min(result.minBounds, transformed);
      result.maxBounds = glm::max(result.maxBounds, transformed);
    }
    return result;
  }

  static std::optional<BoxSolid> intersectBoxes(const BoxSolid &a,
                                                const BoxSolid &b) {
    BoxSolid result{};
    result.minBounds = glm::max(a.minBounds, b.minBounds);
    result.maxBounds = glm::min(a.maxBounds, b.maxBounds);
    result.color = a.color;
    if (!hasPositiveSpan(result)) {
      return std::nullopt;
    }
    return result;
  }

  static glm::vec3 axisDirection(AxisIndex axis, float sign) {
    glm::vec3 direction(0.0f);
    direction[axis] = sign;
    return direction;
  }

  static std::array<AxisIndex, 2> remainingAxes(AxisIndex axis) {
    if (axis == 0) {
      return {1, 2};
    }
    if (axis == 1) {
      return {0, 2};
    }
    return {0, 1};
  }

  static std::optional<AxisIndex> throughAxisForCut(const BoxSolid &host,
                                                    const BoxSolid &cut) {
    constexpr float kEpsilon = 1.0e-4f;
    for (AxisIndex axis = 0; axis < 3; ++axis) {
      if (std::abs(cut.minBounds[axis] - host.minBounds[axis]) > kEpsilon ||
          std::abs(cut.maxBounds[axis] - host.maxBounds[axis]) > kEpsilon) {
        continue;
      }

      const auto [firstAxis, secondAxis] = remainingAxes(axis);
      if (cut.minBounds[firstAxis] <= host.minBounds[firstAxis] + kEpsilon ||
          cut.maxBounds[firstAxis] >= host.maxBounds[firstAxis] - kEpsilon ||
          cut.minBounds[secondAxis] <= host.minBounds[secondAxis] + kEpsilon ||
          cut.maxBounds[secondAxis] >= host.maxBounds[secondAxis] - kEpsilon) {
        continue;
      }
      return axis;
    }
    return std::nullopt;
  }

  static glm::vec3 pointOnPlane(AxisIndex fixedAxis, float fixedValue,
                                AxisIndex axisA, float valueA, AxisIndex axisB,
                                float valueB) {
    glm::vec3 point(0.0f);
    point[fixedAxis] = fixedValue;
    point[axisA] = valueA;
    point[axisB] = valueB;
    return point;
  }

  static void appendRectOnPlane(std::vector<TriangleVertices> &triangles,
                                AxisIndex fixedAxis, float fixedValue,
                                AxisIndex axisA, float minA, float maxA,
                                AxisIndex axisB, float minB, float maxB,
                                const glm::vec3 &expectedNormal) {
    if (maxA - minA <= 1.0e-4f || maxB - minB <= 1.0e-4f) {
      return;
    }

    const glm::vec3 p00 =
        pointOnPlane(fixedAxis, fixedValue, axisA, minA, axisB, minB);
    const glm::vec3 p10 =
        pointOnPlane(fixedAxis, fixedValue, axisA, maxA, axisB, minB);
    const glm::vec3 p11 =
        pointOnPlane(fixedAxis, fixedValue, axisA, maxA, axisB, maxB);
    const glm::vec3 p01 =
        pointOnPlane(fixedAxis, fixedValue, axisA, minA, axisB, maxB);

    appendCapTriangle(triangles, {p00, p10, p11}, expectedNormal);
    appendCapTriangle(triangles, {p00, p11, p01}, expectedNormal);
  }

  static void appendThroughCapWithHole(std::vector<TriangleVertices> &triangles,
                                       const BoxSolid &host,
                                       const BoxSolid &cut,
                                       AxisIndex throughAxis,
                                       float throughValue,
                                       const glm::vec3 &expectedNormal) {
    const auto [axisA, axisB] = remainingAxes(throughAxis);
    appendRectOnPlane(triangles, throughAxis, throughValue, axisA,
                      host.minBounds[axisA], cut.minBounds[axisA], axisB,
                      host.minBounds[axisB], host.maxBounds[axisB],
                      expectedNormal);
    appendRectOnPlane(triangles, throughAxis, throughValue, axisA,
                      cut.maxBounds[axisA], host.maxBounds[axisA], axisB,
                      host.minBounds[axisB], host.maxBounds[axisB],
                      expectedNormal);
    appendRectOnPlane(triangles, throughAxis, throughValue, axisA,
                      cut.minBounds[axisA], cut.maxBounds[axisA], axisB,
                      host.minBounds[axisB], cut.minBounds[axisB],
                      expectedNormal);
    appendRectOnPlane(triangles, throughAxis, throughValue, axisA,
                      cut.minBounds[axisA], cut.maxBounds[axisA], axisB,
                      cut.maxBounds[axisB], host.maxBounds[axisB],
                      expectedNormal);
  }

  std::optional<MeshGroup> appendBoxWithSingleThroughVoid(const BoxSolid &host,
                                                          const BoxSolid &cut) {
    const auto throughAxis = throughAxisForCut(host, cut);
    if (!throughAxis.has_value()) {
      return std::nullopt;
    }

    const auto [axisA, axisB] = remainingAxes(*throughAxis);
    std::vector<TriangleVertices> triangles;
    triangles.reserve(32u);

    appendThroughCapWithHole(triangles, host, cut, *throughAxis,
                             host.minBounds[*throughAxis],
                             axisDirection(*throughAxis, -1.0f));
    appendThroughCapWithHole(triangles, host, cut, *throughAxis,
                             host.maxBounds[*throughAxis],
                             axisDirection(*throughAxis, 1.0f));

    appendRectOnPlane(triangles, axisA, host.minBounds[axisA], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisB,
                      host.minBounds[axisB], host.maxBounds[axisB],
                      axisDirection(axisA, -1.0f));
    appendRectOnPlane(triangles, axisA, host.maxBounds[axisA], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisB,
                      host.minBounds[axisB], host.maxBounds[axisB],
                      axisDirection(axisA, 1.0f));
    appendRectOnPlane(triangles, axisB, host.minBounds[axisB], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisA,
                      host.minBounds[axisA], host.maxBounds[axisA],
                      axisDirection(axisB, -1.0f));
    appendRectOnPlane(triangles, axisB, host.maxBounds[axisB], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisA,
                      host.minBounds[axisA], host.maxBounds[axisA],
                      axisDirection(axisB, 1.0f));

    appendRectOnPlane(triangles, axisA, cut.minBounds[axisA], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisB, cut.minBounds[axisB],
                      cut.maxBounds[axisB], axisDirection(axisA, 1.0f));
    appendRectOnPlane(triangles, axisA, cut.maxBounds[axisA], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisB, cut.minBounds[axisB],
                      cut.maxBounds[axisB], axisDirection(axisA, -1.0f));
    appendRectOnPlane(triangles, axisB, cut.minBounds[axisB], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisA, cut.minBounds[axisA],
                      cut.maxBounds[axisA], axisDirection(axisB, 1.0f));
    appendRectOnPlane(triangles, axisB, cut.maxBounds[axisB], *throughAxis,
                      host.minBounds[*throughAxis],
                      host.maxBounds[*throughAxis], axisA, cut.minBounds[axisA],
                      cut.maxBounds[axisA], axisDirection(axisB, -1.0f));

    return appendTriangleMesh(triangles, host.color);
  }

  std::optional<MeshGroup>
  appendBoxWithThroughVoids(const BoxSolid &host,
                            std::span<const BoxSolid> cuts) {
    if (cuts.empty())
      return std::nullopt;
    if (cuts.size() == 1u)
      return appendBoxWithSingleThroughVoid(host, cuts.front());
    const auto throughAxis = throughAxisForCut(host, cuts.front());
    if (!throughAxis)
      return std::nullopt;
    for (const auto &cut : cuts)
      if (throughAxisForCut(host, cut) != throughAxis)
        return std::nullopt;
    const auto [axisA, axisB] = remainingAxes(*throughAxis);
    auto rectangle = [&](const BoxSolid &box, float fixed) {
      return std::vector<glm::vec3>{
          pointOnPlane(*throughAxis, fixed, axisA, box.minBounds[axisA], axisB,
                       box.minBounds[axisB]),
          pointOnPlane(*throughAxis, fixed, axisA, box.maxBounds[axisA], axisB,
                       box.minBounds[axisB]),
          pointOnPlane(*throughAxis, fixed, axisA, box.maxBounds[axisA], axisB,
                       box.maxBounds[axisB]),
          pointOnPlane(*throughAxis, fixed, axisA, box.minBounds[axisA], axisB,
                       box.maxBounds[axisB])};
    };
    std::vector<TriangleVertices> triangles;
    for (const float sign : {-1.0f, 1.0f}) {
      const float fixed = sign < 0 ? host.minBounds[*throughAxis]
                                   : host.maxBounds[*throughAxis];
      std::vector<std::vector<glm::vec3>> loops{rectangle(host, fixed)};
      for (const auto &cut : cuts)
        loops.push_back(rectangle(cut, fixed));
      const auto cap = triangulatePlanarLoops(std::move(loops));
      if (!cap)
        return std::nullopt; // Includes intersecting/nested openings.
      for (const auto &triangle : *cap)
        appendCapTriangle(triangles, triangle.positions,
                          axisDirection(*throughAxis, sign));
    }
    auto appendSides = [&](const BoxSolid &box, float outward) {
      for (const float sign : {-1.0f, 1.0f}) {
        appendRectOnPlane(
            triangles, axisA,
            sign < 0 ? box.minBounds[axisA] : box.maxBounds[axisA],
            *throughAxis, host.minBounds[*throughAxis],
            host.maxBounds[*throughAxis], axisB, box.minBounds[axisB],
            box.maxBounds[axisB], axisDirection(axisA, sign * outward));
        appendRectOnPlane(
            triangles, axisB,
            sign < 0 ? box.minBounds[axisB] : box.maxBounds[axisB],
            *throughAxis, host.minBounds[*throughAxis],
            host.maxBounds[*throughAxis], axisA, box.minBounds[axisA],
            box.maxBounds[axisA], axisDirection(axisB, sign * outward));
      }
    };
    appendSides(host, 1.0f);
    for (const auto &cut : cuts)
      appendSides(cut, -1.0f);
    return appendTriangleMesh(triangles, host.color);
  }

  enum class RepresentationUse { Drawable, OpeningCutter };

  struct RepresentationWalk {
    ReferenceWalkBudget budget{65'536};
    std::unordered_set<uint32_t> visiting;
    bool exceeded{};
    uint32_t scope{};
    bool gatheredGuides{};
    bool invalidGuideScope{};
    RepresentationUse use{RepresentationUse::Drawable};
    bool incompleteFacetedCutter{};
    bool hasDrawableBody{};
    bool hasMeshBody{};
    std::vector<uint32_t> boundingBoxes;
    struct Guide {
      uint32_t id, context;
      glm::mat4 transform;
    };
    std::vector<Guide> guides;
  };

  uint32_t representationContext(const Entity &rep) const {
    auto ref = firstRef(rep, 0);
    for (unsigned depth = 0; ref && depth < 64; ++depth) {
      const auto *context = entity(*ref);
      if (!context || context->type != "IFCGEOMETRICREPRESENTATIONSUBCONTEXT")
        break;
      ref = firstRef(*context, 6);
    }
    return ref.value_or(0);
  }

  glm::mat4 representationMapFrame(const Entity &map) const {
    const auto origin = firstRef(map, 0);
    return origin ? glm::inverse(axis2Placement3D(*origin)) : glm::mat4(1);
  }

  glm::mat4 mappedItemFrame(const Entity &item) const {
    const auto target = firstRef(item, 1);
    return target ? cartesianTransformationOperator3D(*target) : glm::mat4(1);
  }

  // Follow only representation ownership links. In particular an offset's
  // BasisCurve and a pcurve's BasisSurface do not introduce sibling guides.
  void gatherGuides(uint32_t ref, const glm::mat4 &transform, uint32_t context,
                    ReferenceWalkBudget &budget,
                    std::unordered_set<uint32_t> &visiting,
                    RepresentationWalk &walk) const {
    if (walk.invalidGuideScope || !entity(ref))
      return;
    if (!budget.visit(visiting.size()) || !visiting.insert(ref).second) {
      walk.invalidGuideScope = true;
      return;
    }
    if (budget.remaining % 1024 == 0)
      checkCancellation();
    const auto &source = *entity(ref);
    const auto child = [&](uint32_t id, const glm::mat4 &frame, uint32_t ctx) {
      gatherGuides(id, frame, ctx, budget, visiting, walk);
    };
    const auto children = [&](size_t index, uint32_t ctx) {
      for (const auto &item : asList(argAt(source, index))) {
        if (walk.invalidGuideScope)
          break;
        if (item.kind == StepValue::Kind::Ref)
          child(item.ref, transform, ctx);
      }
    };
    if (source.type == "IFCPRODUCTDEFINITIONSHAPE") {
      children(2, context);
    } else if (source.type == "IFCSHAPEREPRESENTATION") {
      children(3, context ? context : representationContext(source));
    } else if (source.type == "IFCGEOMETRICSET" ||
               source.type == "IFCGEOMETRICCURVESET") {
      children(0, context);
    } else if (source.type == "IFCMAPPEDITEM") {
      if (const auto map = firstRef(source, 0))
        child(*map, transform * mappedItemFrame(source), context);
    } else if (source.type == "IFCREPRESENTATIONMAP") {
      if (const auto rep = firstRef(source, 1))
        child(*rep, transform * representationMapFrame(source), context);
    } else if (source.type == "IFCSTYLEDITEM") {
      if (const auto item = firstRef(source, 0))
        child(*item, transform, context);
    } else if (source.type == "IFCOFFSETCURVEBYDISTANCES") {
      const auto *tag = argAt(source, 2);
      if (tag && tag->kind == StepValue::Kind::String && !tag->text.empty()) {
        if (walk.guides.size() >= 1024)
          walk.invalidGuideScope = true;
        else
          walk.guides.push_back({ref, context, transform});
      }
    }
    visiting.erase(ref);
  }

  struct SectionedGuides {
    std::vector<uint32_t> sameFrame, differentFrame;
  };

  SectionedGuides sectionedGuides(RepresentationWalk &walk,
                                  const glm::mat4 &transform,
                                  uint32_t context) const {
    if (!walk.gatheredGuides) {
      walk.gatheredGuides = true;
      ReferenceWalkBudget budget{65'536};
      std::unordered_set<uint32_t> visiting;
      gatherGuides(walk.scope, glm::mat4(1), 0, budget, visiting, walk);
    }
    SectionedGuides result;
    for (const auto &guide : walk.guides) {
      if (guide.context == context && guide.transform == transform)
        result.sameFrame.push_back(guide.id);
      else
        result.differentFrame.push_back(guide.id);
    }
    for (auto *ids : {&result.sameFrame, &result.differentFrame}) {
      std::ranges::sort(*ids);
      const auto duplicates = std::ranges::unique(*ids);
      ids->erase(duplicates.begin(), duplicates.end());
    }
    // A mapped assembly can be instanced in several frames. A guide from the
    // same source occurrence belongs to this instance if a local copy exists.
    std::erase_if(result.differentFrame, [&](uint32_t id) {
      return std::ranges::binary_search(result.sameFrame, id);
    });
    return result;
  }

  static bool curveMayContainPcurve(std::string_view type) {
    return type == "IFCPCURVE" || type == "IFCSURFACECURVE" ||
           type == "IFCINTERSECTIONCURVE" || type == "IFCSEAMCURVE" ||
           type == "IFCTRIMMEDCURVE" || type == "IFCCURVESEGMENT" ||
           type == "IFCCOMPOSITECURVE" || type == "IFCOFFSETCURVE2D" ||
           type == "IFCOFFSETCURVE3D" || type == "IFCOFFSETCURVEBYDISTANCES" ||
           type == "IFCCOMPOSITECURVEONSURFACE" || type == "IFCBOUNDARYCURVE" ||
           type == "IFCOUTERBOUNDARYCURVE" || type == "IFCGRADIENTCURVE" ||
           type == "IFCSEGMENTEDREFERENCECURVE";
  }

  bool curveUsesSectionedSurface(uint32_t ref) {
    const auto [cached, fresh] =
        sectionedCurveDependencies_.try_emplace(ref, false);
    if (!fresh)
      return cached->second;
    std::unordered_set<uint32_t> seen;
    std::vector<uint32_t> pending{ref};
    for (size_t visits = 0; !pending.empty() && visits < 4096; ++visits) {
      const auto id = pending.back();
      pending.pop_back();
      const auto *source = entity(id);
      if (!source || !seen.insert(id).second)
        continue;
      const auto &type = source->type;
      if (type == "IFCSECTIONEDSURFACE") {
        cached->second = true;
        break;
      }
      if (type == "IFCPCURVE" || type == "IFCRECTANGULARTRIMMEDSURFACE" ||
          type == "IFCCURVEBOUNDEDSURFACE") {
        if (const auto basis = firstRef(*source, 0))
          pending.push_back(*basis);
      } else if (curveMayContainPcurve(type) ||
                 type == "IFCCOMPOSITECURVESEGMENT" ||
                 type == "IFCREPARAMETRISEDCOMPOSITECURVESEGMENT") {
        for (const auto &value : source->args.list) {
          if (value.kind == StepValue::Kind::Ref)
            pending.push_back(value.ref);
          else if (value.kind == StepValue::Kind::List)
            for (const auto &member : value.list) {
              if (pending.size() >= 4096)
                break;
              if (member.kind == StepValue::Kind::Ref)
                pending.push_back(member.ref);
            }
        }
      }
    }
    return cached->second;
  }

  std::optional<MeshGroup> appendRenderCurve(uint32_t id,
                                             std::span<const glm::vec3> points,
                                             CurveStrokeStyles stroke) {
    const auto color = styleColorByItem_.contains(id) ? styleColorByItem_.at(id)
                                                      : defaultColor();
    const auto group = [&](bool metric) {
      return MeshGroup{nextMeshId_++, color, dotbim::GeometryKind::Curves,
                       metric};
    };
    const std::array<size_t, 1> counts{points.size()};
    const float pickRadius = .005f / unitScale_;
    const double width =
        stroke.width ? curveStrokesByStyle_.at(stroke.width).width : 0.;
    if (stroke.pattern) {
      const auto &pattern = curveStrokesByStyle_.at(stroke.pattern).pattern;
      if (const auto dashed =
              detail::splitIfcCurveStroke(points, counts, pattern, stop_)) {
        if (width > 0 &&
            appendMetricPolylineGeometry(model_, dashed->points, dashed->counts,
                                         dashed->dots, nextMeshId_, width, stop_))
          return group(true);
        if (dashed->dots.empty() &&
            appendPolylineGeometry(model_, dashed->points, dashed->counts,
                                   nextMeshId_, pickRadius, stop_))
          return group(false);
      }
    }
    if (width > 0 &&
        appendMetricPolylineGeometry(model_, points, counts, {}, nextMeshId_,
                                     width, stop_))
      return group(true);
    if (appendPolylineGeometry(model_, points, counts, nextMeshId_, pickRadius,
                               stop_))
      return group(false);
    return std::nullopt;
  }

  std::vector<glm::vec3> authoredServiceAxisSegments(uint32_t id) const {
    // Sample the authored geometry before curve display styles split dashes or
    // expand a metric stroke into triangles.
    std::string error;
    // The element transform restores the curve's local origin. Keep route
    // endpoints in the same frame as the rendered stroke.
    glm::vec3 origin(0.f);
    const auto points = readRenderCurve(id, error, 65536, 1, {}, {}, &origin);
    std::vector<glm::vec3> segments;
    if (points.size() < 2)
      return segments;
    segments.reserve(2 * (points.size() - 1));
    for (size_t point = 1; point < points.size(); ++point) {
      if ((point % 1024u) == 0u)
        checkCancellation();
      if (points[point - 1] != points[point]) {
        segments.push_back(points[point - 1]);
        segments.push_back(points[point]);
      }
    }
    return segments;
  }

  const MeshGroup *contextualGeometry(const Entity &source,
                                      SectionedGuides guides,
                                      CurveStrokeStyles stroke,
                                      std::string &error) {
    const auto [entry, fresh] = contextualGeometry_.try_emplace(
        std::tuple(source.id, stroke, std::move(guides.sameFrame),
                   std::move(guides.differentFrame)));
    auto &[group, reason] = entry->second;
    if (!fresh) {
      error = reason;
      return group ? &*group : nullptr;
    }
    const auto &[id, strokeId, sameFrame, differentFrame] = entry->first;
    const auto color = styleColorByItem_.contains(id) ? styleColorByItem_.at(id)
                                                      : defaultColor();
    if (source.type == "IFCSECTIONEDSURFACE") {
      const auto points = detail::readIfcSectionedSurfaceMesh(
          entities_, id, unitScale_, projectPlaneAngleScale(), reason,
          sameFrame, stop_, differentFrame);
      checkCancellation();
      if (!points.empty()) {
        std::vector<TriangleVertices> triangles;
        triangles.reserve(points.size());
        for (const auto &t : points)
          triangles.push_back(
              {{glm::vec3(t[0]), glm::vec3(t[1]), glm::vec3(t[2])}});
        group = appendTriangleMesh(triangles, color);
        if (!group)
          reason =
              "Sectioned surface collapses at renderer coordinate precision";
      }
    } else {
      glm::vec3 origin(0.f);
      const auto points =
          readRenderCurve(id, reason, 65536, 1, sameFrame, differentFrame, &origin);
      group = appendRenderCurve(id, points, strokeId);
      if (group)
        group->localOrigin = origin;
      if (!group && reason.empty())
        reason = "Invalid or excessive curve tessellation";
    }
    error = reason;
    return group ? &*group : nullptr;
  }

  bool collectGeometryInstances(uint32_t ref, const glm::mat4 &transform,
                                std::vector<GeometryInstance> &instances,
                                const Entity *product = nullptr,
                                RepresentationUse use = RepresentationUse::Drawable) {
    RepresentationWalk walk;
    walk.scope = ref;
    walk.use = use;
    const auto originalSize = instances.size();
    collectGeometryInstances(ref, transform, instances, walk, product);
    if (walk.exceeded) {
      // An incomplete representation can also be used as a Boolean cutter.
      // Discard its instances so it cannot silently alter the host solid.
      instances.resize(originalSize);
      reportGeometryIssue(ref, product, "Representation reference walk exceeds its budget");
    } else if (walk.incompleteFacetedCutter) {
      // The box fast path has no product diagnostics to inspect. Discard
      // the entire cutter here so neither path subtracts a partial solid.
      instances.resize(originalSize);
    } else if (!walk.hasDrawableBody) {
      for (const auto box : walk.boundingBoxes)
        reportGeometryIssue(box, product, "Bounding box without a drawable Body representation");
    }
    return walk.hasMeshBody && instances.size() > originalSize;
  }

  void
  collectGeometryInstances(uint32_t ref, const glm::mat4 &transform,
                           std::vector<GeometryInstance> &instances,
                           RepresentationWalk &walk, const Entity *product,
                           CurvePresentation presentation = {},
                           uint32_t context = 0) {
    if (!walk.budget.visit(walk.visiting.size())) {
      walk.exceeded = true;
      return;
    }
    if (!walk.visiting.insert(ref).second) {
      reportGeometryIssue(ref, product, "Cyclic representation reference");
      return;
    }
    struct VisitGuard {
      std::unordered_set<uint32_t> &set;
      uint32_t ref;
      ~VisitGuard() { set.erase(ref); }
    } guard{walk.visiting, ref};
    const Entity *source = entity(ref);
    if (source == nullptr) {
      reportGeometryIssue(ref, product, "Missing representation entity");
      return;
    }

    applyCurvePresentation(ref, presentation);
    const auto &curveColor = presentation.color;
    const auto stroke = presentation.stroke;

    const auto *tag = argAt(*source, 2);
    const bool isGuide = source->type == "IFCOFFSETCURVEBYDISTANCES" && tag &&
                         tag->kind == StepValue::Kind::String &&
                         !tag->text.empty();
    const bool sectioned = source->type == "IFCSECTIONEDSURFACE";
    if (sectioned || (curveMayContainPcurve(source->type) && !isGuide &&
                      curveUsesSectionedSurface(ref))) {
      auto guides = sectionedGuides(walk, transform, context);
      if (walk.invalidGuideScope) {
        reportGeometryIssue(ref, product,
                            "Invalid or excessive sectioned-surface guide "
                            "representation scope");
        return;
      }
      if (sectioned || !guides.sameFrame.empty() ||
          !guides.differentFrame.empty()) {
        std::string error;
        const auto *group = contextualGeometry(
            *source, std::move(guides), sectioned ? CurveStrokeStyles{} : stroke,
            error);
        if (group)
          instances.push_back({ref, transform, curveColor, group});
        else
          reportGeometryIssue(
              ref, product,
              error.empty() ? "Sectioned surface produced no drawable geometry"
                            : std::move(error));
        return;
      }
    }

    if (detail::isCurveEntity(source->type)) {
      if (stroke.width || stroke.pattern) {
        std::string error;
        if (const auto *group =
                contextualGeometry(*source, {}, stroke, error))
          instances.push_back({ref, transform, curveColor, group,
                               presentation.authoredServiceAxis});
        else
          reportGeometryIssue(ref, product, std::move(error));
        return;
      }
      if (!groupsByItem_.contains(ref) && !conversionErrors_.contains(ref)) {
        std::string error;
        glm::vec3 origin(0.f);
        const auto points = readRenderCurve(ref, error, 65536, 1, {}, {}, &origin);
        if (auto group = appendRenderCurve(ref, points, {})) {
          group->localOrigin = origin;
          groupsByItem_[ref] = {*group};
        } else {
          conversionErrors_[ref] =
              error.empty() ? "Invalid curve points/indices, disconnected "
                              "segments, or excessive curve tessellation"
                            : error;
        }
      }
      if (groupsByItem_.contains(ref))
        instances.push_back({ref, transform, curveColor, nullptr,
                             presentation.authoredServiceAxis});
      else
        reportGeometryIssue(ref, product, conversionErrors_.at(ref));
      return;
    }

    if (source->type == "IFCVERTEXPOINT" || source->type == "IFCCARTESIANPOINT" ||
        source->type == "IFCEDGE") {
      if (walk.use == RepresentationUse::OpeningCutter)
        return;
      const auto vertex = [&](const Entity *item) -> std::optional<glm::dvec3> {
        if (!item)
          return std::nullopt;
        if (item->type == "IFCVERTEXPOINT") {
          const auto point = firstRef(*item, 0);
          item = point ? entity(*point) : nullptr;
        }
        return item ? semanticCoordinates(item->id, "IFCCARTESIANPOINT", 3)
                    : std::nullopt;
      };
      if (!groupsByItem_.contains(ref)) {
        if (source->type == "IFCEDGE") {
          const auto start = firstRef(*source, 0), end = firstRef(*source, 1);
          const auto a = vertex(start ? entity(*start) : nullptr);
          const auto b = vertex(end ? entity(*end) : nullptr);
          if (a && b && *a != *b) {
            const glm::vec3 origin(*a);
            const std::array<glm::vec3, 2> line{
                glm::vec3(*a - glm::dvec3(origin)),
                glm::vec3(*b - glm::dvec3(origin))};
            if (auto group = appendRenderCurve(ref, line, stroke)) {
              group->localOrigin = origin;
              groupsByItem_[ref] = {*group};
            }
          }
        } else if (const auto p = vertex(source)) {
          // Use the native BIM point path. Keep its pick proxy near the
          // origin even for large survey coordinates.
          const glm::vec3 origin(*p);
          const std::array<glm::vec3, 1> point{glm::vec3(*p - glm::dvec3(origin))};
          if (std::isfinite(glm::length(origin)) &&
              ifcx::AppendReviewPointCloud(model_, point, {}, nextMeshId_, stop_)) {
            groupsByItem_[ref] = {{nextMeshId_++, defaultColor(),
                                   dotbim::GeometryKind::Points, false, true, origin}};
          }
        }
      }
      if (groupsByItem_.contains(ref))
        instances.push_back({ref, transform, curveColor});
      else
        reportGeometryIssue(ref, product, "Invalid 3D point or topological edge");
      return;
    }

    if (source->type == "IFCGEOMETRICCURVESET" ||
        source->type == "IFCGEOMETRICSET") {
      const auto *items = argAt(*source, 0);
      if (!items || items->kind != StepValue::Kind::List ||
          items->list.empty()) {
        reportGeometryIssue(ref, product, "Missing geometric set items");
        return;
      }
      for (const auto &item : items->list) {
        if (walk.exceeded)
          return;
        if (item.kind == StepValue::Kind::Ref)
          collectGeometryInstances(item.ref, transform, instances, walk,
                                   product, presentation, context);
        else if (!walk.budget.visit(walk.visiting.size()))
          walk.exceeded = true;
        else
          reportGeometryIssue(ref, product,
                              "Invalid geometric set item reference");
      }
      return;
    }
    if (source->type == "IFCCSGSOLID" || isCsgPrimitive(source->type) ||
        source->type == "IFCBOOLEANRESULT" ||
        source->type == "IFCBOOLEANCLIPPINGRESULT") {
      if (!groupsByItem_.contains(ref)) {
        if (auto solid = evaluateSolid(ref)) {
          auto groups = appendSolidMesh(
              *solid, displayCutTolerance(ref), styleColorByItem_.contains(ref)
                          ? std::optional(styleColorByItem_.at(ref))
                          : std::nullopt);
          if (!groups.empty())
            groupsByItem_[ref] = std::move(groups);
        }
      }
      if (groupsByItem_.contains(ref))
        instances.push_back({ref, transform, curveColor});
      else if (const auto failure = solidErrors_.find(ref);
               failure != solidErrors_.end())
        reportGeometryIssue(ref, product, *failure->second);
      else
        reportGeometryIssue(ref, product, "Boolean result contains no drawable geometry");
      return;
    }
    if (source->type == "IFCSURFACEOFLINEAREXTRUSION" ||
        source->type == "IFCSURFACEOFREVOLUTION" ||
        source->type == "IFCRECTANGULARTRIMMEDSURFACE") {
      if (!groupsByItem_.contains(ref) && !conversionErrors_.contains(ref)) {
        std::string error;
        const Entity *basis = source;
        for (unsigned depth = 0;
             basis && basis->type == "IFCRECTANGULARTRIMMEDSURFACE" &&
             depth < 64;
             ++depth) {
          const auto baseRef = firstRef(*basis, 0);
          basis = baseRef ? entity(*baseRef) : nullptr;
        }
        if (!basis || (basis->type != "IFCSURFACEOFLINEAREXTRUSION" &&
                       basis->type != "IFCSURFACEOFREVOLUTION")) {
          error =
              "Standalone rectangular trim requires a supported swept basis";
        } else {
          std::vector<detail::ParametricSurface> charts;
          const bool hasCharts = detail::readIfcSurfaceCharts(
              entities_, ref, unitScale_, projectPlaneAngleScale(), charts,
              error, stop_);
          container::util::checkModelImportCancellation(stop_);
          if (hasCharts) {
            const auto mesh = detail::meshIfcSweptSurfaces(
                charts, source->type == "IFCSURFACEOFLINEAREXTRUSION",
                unitScale_, stop_, error);
            if (mesh) {
              std::vector<TriangleVertices> triangles;
              triangles.reserve(mesh->size());
              for (const auto &triangle : *mesh)
                triangles.push_back({triangle.positions, triangle.normals});
              const auto apex = charts.size() == 1 && charts.front().standaloneApex
                  ? std::optional(glm::vec3(charts.front().standaloneApex->point))
                  : std::nullopt;
              if (auto group = appendTriangleMesh(
                      triangles, styleColorByItem_.contains(ref)
                                     ? styleColorByItem_.at(ref)
                                     : defaultColor(),
                      apex))
                groupsByItem_[ref] = {*group};
              else
                error =
                    "Swept surface collapses at renderer coordinate precision";
            }
          }
        }
        if (!groupsByItem_.contains(ref))
          conversionErrors_[ref] =
              source->type + " #" + std::to_string(ref) + ": " + error;
      }
      if (groupsByItem_.contains(ref))
        instances.push_back({ref, transform, curveColor});
      else
        reportGeometryIssue(ref, product, conversionErrors_.at(ref));
      return;
    }
    if (source->type == "IFCFACETEDBREP" || source->type == "IFCPOLYGONALFACESET" ||
        source->type == "IFCADVANCEDBREP" || source->type == "IFCADVANCEDBREPWITHVOIDS") {
      const auto recovery = faceBasedSurfaceErrors_.find(ref);
      if (walk.use == RepresentationUse::OpeningCutter &&
          (!groupsByItem_.contains(ref) || recovery != faceBasedSurfaceErrors_.end()))
        walk.incompleteFacetedCutter = true;
      if (recovery != faceBasedSurfaceErrors_.end() && groupsByItem_.contains(ref)) {
        reportGeometryIssue(ref, product, recovery->second);
        if (walk.use == RepresentationUse::Drawable)
          instances.push_back({ref, transform, curveColor});
        return;
      }
    }
    if (source->type == "IFCFACEBASEDSURFACEMODEL" ||
        source->type == "IFCSHELLBASEDSURFACEMODEL") {
      if (walk.use == RepresentationUse::OpeningCutter)
        return;
      const bool drawable = groupsByItem_.contains(ref);
      if (drawable)
        instances.push_back({ref, transform, curveColor});
      if (const auto error = faceBasedSurfaceErrors_.find(ref);
          error != faceBasedSurfaceErrors_.end())
        reportGeometryIssue(ref, product, error->second);
      else if (!drawable)
        reportGeometryIssue(ref, product, "Invalid or unsupported shape data");
      return;
    }
    if (source->type == "IFCTRIANGULATEDFACESET" ||
        source->type == "IFCTRIANGULATEDIRREGULARNETWORK" ||
        source->type == "IFCPOLYGONALFACESET" ||
        source->type == "IFCFACETEDBREP" ||
        source->type == "IFCFACETEDBREPWITHVOIDS" ||
        source->type == "IFCADVANCEDBREP" ||
        source->type == "IFCADVANCEDBREPWITHVOIDS" ||
        source->type == "IFCEXTRUDEDAREASOLID" ||
        source->type == "IFCEXTRUDEDAREASOLIDTAPERED" ||
        source->type == "IFCSECTIONEDSOLIDHORIZONTAL" ||
        source->type == "IFCSWEPTDISKSOLID" ||
        source->type == "IFCSWEPTDISKSOLIDPOLYGONAL") {
      if (groupsByItem_.contains(ref))
        instances.push_back({ref, transform, curveColor});
      else {
        std::string reason = conversionErrors_.contains(ref)
                                 ? conversionErrors_.at(ref)
                                 : "Invalid or unsupported shape data";
        if (source->type == "IFCEXTRUDEDAREASOLID" ||
            source->type == "IFCEXTRUDEDAREASOLIDTAPERED") {
          if (const auto profileRef = firstRef(*source, 0)) {
            const auto *profile = entity(*profileRef);
            reason +=
                "; profile " +
                (profile ? profile->type : std::string("MISSING_ENTITY")) +
                " #" + std::to_string(*profileRef);
          }
        }
        reportGeometryIssue(ref, product, std::move(reason));
      }
      return;
    }

    if (source->type == "IFCPRODUCTDEFINITIONSHAPE") {
      for (const auto &rep : asList(argAt(*source, 2))) {
        if (walk.exceeded) return;
        if (rep.kind == StepValue::Kind::Ref) {
          // A Body and a Reference can be supplied on the same opening.
          // The direct shape walk used for navigation still needs the latter.
          if (walk.use == RepresentationUse::OpeningCutter) {
            const auto *shape = entity(rep.ref);
            if (shape && shape->type == "IFCSHAPEREPRESENTATION" &&
                upperAscii(stringValue(argAt(*shape, 1)).value_or("")) == "REFERENCE")
              continue;
          }
          collectGeometryInstances(rep.ref, transform, instances, walk, product,
                                   presentation, context);
        } else if (!walk.budget.visit(walk.visiting.size()))
          walk.exceeded = true;
        else
          reportGeometryIssue(ref, product, "Invalid representation reference");
      }
      return;
    }

    if (source->type == "IFCSHAPEREPRESENTATION" ||
        source->type == "IFCTOPOLOGYREPRESENTATION") {
      if (!context)
        context = representationContext(*source);
      const auto identifier = stringValue(argAt(*source, 1)).value_or("");
      const auto representationType = stringValue(argAt(*source, 2)).value_or("");
      using geometry::detail::serviceRouteTokenEquals;
      const auto items = asList(argAt(*source, 3));
      // A Box next to the Body is a spatial hint. Never draw it as a
      // substitute solid or hide a missing body, even if the Box comes first.
      if (items.size() == 1 && items.front().kind == StepValue::Kind::Ref &&
          serviceRouteTokenEquals(identifier, "Box") &&
          serviceRouteTokenEquals(representationType, "BoundingBox") &&
          validBoundingBox(entity(items.front().ref))) {
        if (!walk.budget.visit(walk.visiting.size()))
          walk.exceeded = true;
        else
          walk.boundingBoxes.push_back(items.front().ref);
        return;
      }
      if (serviceRouteTokenEquals(representationType, "Curve2D")) {
        presentation.authoredServiceAxis = false;
      } else if (serviceRouteTokenEquals(identifier, "Axis") &&
                 (serviceRouteTokenEquals(representationType, "Curve3D") ||
                  serviceRouteTokenEquals(representationType, "MappedRepresentation"))) {
        presentation.authoredServiceAxis = true;
      }
      const auto before = instances.size();
      for (const auto &item : items) {
        if (walk.exceeded) return;
        if (item.kind == StepValue::Kind::Ref)
          collectGeometryInstances(item.ref, transform, instances, walk,
                                   product, presentation, context);
        else if (!walk.budget.visit(walk.visiting.size()))
          walk.exceeded = true;
        else
          reportGeometryIssue(ref, product,
                              "Invalid representation item reference");
      }
      const bool body = serviceRouteTokenEquals(identifier, "Body");
      if (instances.size() > before && body)
        walk.hasDrawableBody = true;
      const bool drafting =
          serviceRouteTokenEquals(identifier, "Profile") ||
          serviceRouteTokenEquals(identifier, "FootPrint") ||
          (serviceRouteTokenEquals(identifier, "Axis") &&
           serviceRouteTokenEquals(representationType, "Curve2D"));
      if (body || drafting) {
        for (size_t i = before; i < instances.size(); ++i) {
          auto &instance = instances[i];
          const auto &group = instance.contextualGroup
                                  ? *instance.contextualGroup
                                  : groupsByItem_.at(instance.geometryId).front();
          if (body && group.geometryKind == dotbim::GeometryKind::Mesh)
            walk.hasMeshBody = true;
          if (drafting && group.geometryKind == dotbim::GeometryKind::Curves)
            instance.draftingCurve = true;
        }
      }
      return;
    }

    if (source->type == "IFCMAPPEDITEM") {
      const auto sourceRef = firstRef(*source, 0);
      if (!sourceRef.has_value()) {
        reportGeometryIssue(ref, product, "Missing mapped representation");
        return;
      }
      collectGeometryInstances(*sourceRef, transform * mappedItemFrame(*source),
                               instances, walk, product, presentation, context);
      return;
    }

    if (source->type == "IFCREPRESENTATIONMAP") {
      const auto mappedRepRef = firstRef(*source, 1);
      if (!mappedRepRef.has_value()) {
        reportGeometryIssue(ref, product, "Missing mapped representation");
        return;
      }
      collectGeometryInstances(*mappedRepRef,
                               transform * representationMapFrame(*source),
                               instances, walk, product, presentation, context);
      return;
    }

    if (source->type == "IFCSTYLEDITEM") {
      if (const auto itemRef = firstRef(*source, 0); itemRef.has_value()) {
        collectGeometryInstances(*itemRef, transform, instances, walk, product,
                                 presentation, context);
      }
      return;
    }
    reportGeometryIssue(ref, product, "Unsupported shape representation");
  }

  void reportGeometryIssue(uint32_t ref, const Entity *product,
                           std::string reason) {
    if (product == nullptr)
      return;
    const Entity *item = entity(ref);
    auto &diagnostics = model_.importReport.diagnostics;
    const uint64_t key = (uint64_t(product->id) << 32u) | ref;
    if (!diagnosedItems_.insert(key).second)
      return;
    diagnostics.push_back(
        {item ? item->type : "MISSING_ENTITY", ref, product->id,
         stringValue(argAt(*product, 0)).value_or(""), std::move(reason)});
  }

  void finishImportReport() {
    auto &report = model_.importReport;
    report.completeness = model_.elements.empty() ? ImportCompleteness::Failed
                          : report.diagnostics.empty()
                              ? ImportCompleteness::Complete
                              : ImportCompleteness::Partial;
    for (const auto &d : report.diagnostics)
      ++report.representationWarnings[d.representationType];
    // Raw geometry fixtures have no products; color groups are not products.
  }

  void appendDrawable(dotbim::Element element, glm::mat4 productFromDrawable,
                      glm::vec3 localOrigin = glm::vec3(0.f)) {
    if (localOrigin != glm::vec3(0.f)) {
      element.transform = glm::translate(element.transform, localOrigin);
      productFromDrawable = glm::translate(productFromDrawable, localOrigin);
    }
    model_.elements.push_back(std::move(element));
    if (revision_)
      revision_->productFromDrawable.push_back(productFromDrawable);
  }

  static bool canUseAsSolid(const MeshGroup &group) {
    return group.geometryKind == dotbim::GeometryKind::Mesh && !group.surfaceOnly;
  }

  bool canUseAsSolid(const GeometryInstance &instance) const {
    return !instance.contextualGroup &&
           canUseAsSolid(groupsByItem_.at(instance.geometryId).front());
  }

  std::optional<glm::mat4> preciseOpeningPlacement(const Entity &host, const Entity &opening) {
    const auto productPlacement = [&](const Entity &product) -> std::optional<glm::dmat4> {
      const auto reference = firstRef(product, 5);
      return reference ? semanticLocalPlacement(*reference) : std::optional{glm::dmat4(1.0)};
    };
    const auto hostPose = productPlacement(host);
    const auto openingPose = productPlacement(opening);
    if (!hostPose || !openingPose)
      return std::nullopt;
    const glm::dmat3 hostInverseRotation = glm::transpose(glm::dmat3(*hostPose));
    glm::dmat4 relative(hostInverseRotation * glm::dmat3(*openingPose));
    relative[3] = glm::dvec4(hostInverseRotation * glm::dvec3((*openingPose)[3] - (*hostPose)[3]), 1.0);
    return glm::mat4(relative);
  }

  bool appendVoidedProductElement(const Entity &product,
                                  const glm::mat4 &placement,
                                  std::span<const GeometryInstance> instances,
                                  const ProductMetadata &metadata,
                                  const glm::mat4 &unitTransform) {
    const auto openingIt = openingsByHostProduct_.find(product.id);
    if (openingIt == openingsByHostProduct_.end() ||
        openingIt->second.empty() || instances.size() != 1u) {
      return false;
    }

    const GeometryInstance &hostInstance = instances.front();
    const auto hostBoxIt = boxSolidsByItem_.find(hostInstance.geometryId);
    if (hostBoxIt == boxSolidsByItem_.end()) {
      return false;
    }
    const BoxSolid &hostBox = hostBoxIt->second;

    std::vector<BoxSolid> cuts;
    for (uint32_t openingId : openingIt->second) {
      const Entity *opening = entity(openingId);
      if (!opening || !isOpening(*opening)) {
        return false;
      }
      const auto openingPlacementRef = firstRef(*opening, 5);
      const auto openingRepresentationRef = firstRef(*opening, 6);
      if (!openingRepresentationRef.has_value()) {
        return false;
      }

      std::vector<GeometryInstance> openingInstances;
      collectGeometryInstances(*openingRepresentationRef, glm::mat4(1.0f),
                               openingInstances, nullptr, RepresentationUse::OpeningCutter);
      std::erase_if(openingInstances, [&](const auto &instance) {
        return !canUseAsSolid(instance);
      });
      if (openingInstances.size() != 1u) {
        return false;
      }
      const auto openingBoxIt =
          boxSolidsByItem_.find(openingInstances.front().geometryId);
      if (openingBoxIt == boxSolidsByItem_.end()) {
        return false;
      }

      const auto openingPlacement =
          openingPlacementRef.has_value() ? localPlacement(*openingPlacementRef)
                                          : glm::mat4(1.0f);
      if (!openingPlacement)
        return false;
      glm::mat4 openingToHostGeometry =
          glm::inverse(hostInstance.transform) * glm::inverse(placement) *
          *openingPlacement * openingInstances.front().transform;
      if (revision_) {
        const auto relative = preciseOpeningPlacement(product, *opening);
        if (!relative)
          return false;
        openingToHostGeometry = glm::inverse(hostInstance.transform) * *relative *
                                openingInstances.front().transform;
      }
      // Transforming a rotated box to its AABB would over-cut the host. Only
      // axis-preserving transforms can use this analytic subtraction path.
      for (int column = 0; column < 3; ++column) {
        const auto axis = glm::vec3(openingToHostGeometry[column]);
        const float length = glm::length(axis);
        if (!std::isfinite(length) || length <= 1e-12f)
          return false;
        int nonzero = 0;
        for (int row = 0; row < 3; ++row)
          if (std::abs(axis[row]) > length * 1e-5f)
            ++nonzero;
        if (nonzero != 1)
          return false;
      }
      const BoxSolid openingBox =
          transformBox(openingBoxIt->second, openingToHostGeometry);
      const auto cutBox = intersectBoxes(hostBox, openingBox);
      if (!cutBox.has_value()) {
        return false;
      }
      cuts.push_back(*cutBox);
    }

    auto group = appendBoxWithThroughVoids(hostBox, cuts);
    if (!group.has_value()) {
      return false;
    }

    container::geometry::dotbim::Element element{};
    element.meshId = group->meshId;
    element.transform = unitTransform * placement * hostInstance.transform;
    element.color = group->color;
    element.type = product.type;
    applyProductMetadata(element, metadata);
    appendDrawable(std::move(element), hostInstance.transform);
    return true;
  }

  static std::optional<manifold::mat3x4>
  solidTransform(const glm::mat4 &matrix) {
    manifold::mat3x4 result;
    for (int column = 0; column < 4; ++column)
      for (int row = 0; row < 3; ++row) {
        if (!std::isfinite(matrix[column][row]))
          return std::nullopt;
        result[column][row] = matrix[column][row];
      }
    if (std::abs(glm::determinant(glm::mat3(matrix))) < 1e-12f)
      return std::nullopt;
    return result;
  }

  bool appendKernelVoidedProduct(const Entity &product,
                                 const glm::mat4 &placement,
                                 const std::vector<GeometryInstance> &instances,
                                 const ProductMetadata &metadata,
                                 const glm::mat4 &unitTransform) {
    const auto openings = openingsByHostProduct_.find(product.id);
    if (openings == openingsByHostProduct_.end() || instances.empty())
      return false;
    std::vector<manifold::Manifold> cuts;
    std::unordered_set<uint32_t> cutOrigins;
    const auto inverseHost = glm::inverse(placement);
    for (auto openingId : openings->second) {
      const auto *opening = entity(openingId);
      if (!opening || !isOpening(*opening))
        return false;
      const auto rep = firstRef(*opening, 6), location = firstRef(*opening, 5);
      if (!rep)
        return false;
      std::vector<GeometryInstance> openingInstances;
      const size_t warningStart = model_.importReport.diagnostics.size();
      collectGeometryInstances(*rep, glm::mat4(1), openingInstances, &product,
                               RepresentationUse::OpeningCutter);
      std::erase_if(openingInstances, [&](const auto &instance) {
        return !canUseAsSolid(instance);
      });
      if (openingInstances.empty() ||
          model_.importReport.diagnostics.size() != warningStart)
        return false;
      const auto openingPlacement =
          location ? localPlacement(*location) : glm::mat4(1);
      if (!openingPlacement)
        return false;
      std::optional<glm::mat4> relative;
      if (revision_) {
        relative = preciseOpeningPlacement(product, *opening);
        if (!relative)
          return false;
      }
      for (const auto &instance : openingInstances) {
        auto cut = evaluateSolid(instance.geometryId);
        const auto transform = solidTransform(
            (relative ? *relative : inverseHost * *openingPlacement) * instance.transform);
        if (!cut || !transform)
          return false;
        for (auto original : cut->GetMeshGL64().runOriginalID)
          cutOrigins.insert(original);
        cuts.push_back(cut->Transform(*transform));
      }
    }
    std::vector<std::pair<manifold::Manifold, glm::vec4>> results;
    for (const auto &instance : instances) {
      auto host = evaluateSolid(instance.geometryId);
      const auto transform = solidTransform(instance.transform);
      if (!host || !transform)
        return false;
      *host = host->Transform(*transform);
      for (const auto &cut : cuts) {
        checkCancellation();
        *host = host->Boolean(cut, manifold::OpType::Subtract);
      }
      if (host->Status() != manifold::Manifold::Error::NoError)
        return false;
      const auto &groups = groupsByItem_.at(instance.geometryId);
      results.emplace_back(*host, groups.empty() ? defaultColor()
                                                 : groups.front().color);
    }
    const size_t start = model_.elements.size();
    // Append only after every cut succeeds so failed operations retain the
    // original host atomically. New cut surfaces inherit the host material.
    for (size_t i = 0; i < results.size(); ++i) {
      const auto &[solid, color] = results[i];
      for (const auto &group :
           appendSolidMesh(solid, displayCutTolerance(instances[i].geometryId),
                           std::nullopt, &cutOrigins, color)) {
        dotbim::Element element{};
        element.meshId = group.meshId;
        element.color = group.color;
        element.transform = unitTransform * placement;
        element.type = product.type;
        applyProductMetadata(element, metadata);
        appendDrawable(std::move(element), glm::mat4(1.0f));
      }
    }
    if (model_.elements.size() == start)
      reportGeometryIssue(
          product.id, &product,
          "Opening subtraction removed all drawable host geometry");
    return true;
  }

  // Only fold segments that participate in an alignment representation.
  // Its gradient/cant profiles live in station coordinates, and its final
  // zero-length segment is an end marker. The parent curve evaluates both.
  std::unordered_set<uint32_t> alignmentDesignSegments() const {
    std::unordered_set<uint32_t> result;
    std::unordered_set<uint32_t> visited;
    for (const auto id : alignmentIds_) {
      checkCancellation();
      const auto &product = entities_.at(id);
      const auto shapeId = firstRef(product, 6);
      const auto *shape = shapeId ? entity(*shapeId) : nullptr;
      if (!shape || shape->type != "IFCPRODUCTDEFINITIONSHAPE")
        continue;
      for (const auto rep : refList(argAt(*shape, 2))) {
        const auto *source = entity(rep);
        if (!source || source->type != "IFCSHAPEREPRESENTATION")
          continue;
        for (const auto item : refList(argAt(*source, 3))) {
          auto *curve = entity(item);
          while (curve && visited.insert(curve->id).second) {
            const bool profile = curve->type == "IFCGRADIENTCURVE" ||
                                 curve->type == "IFCSEGMENTEDREFERENCECURVE";
            if (!profile && curve->type != "IFCCOMPOSITECURVE")
              break;
            const auto segments = refList(argAt(*curve, 0));
            for (const auto segmentId : segments) {
              const auto *segment = entity(segmentId);
              if (!segment || segment->type != "IFCCURVESEGMENT")
                continue;
              const auto length = asList(argAt(*segment, 3));
              if (profile || (segmentId == segments.back() && length.size() == 1 &&
                              numberValue(&length.front()) == 0.0))
                result.insert(segmentId);
            }
            const auto base = profile ? firstRef(*curve, 2) : std::nullopt;
            curve = base ? entity(*base) : nullptr;
          }
        }
      }
    }
    return result;
  }

  bool isAlignmentDesignOnly(const Entity &shape,
                             const std::unordered_set<uint32_t> &segments) const {
    const auto reps = asList(argAt(shape, 2));
    if (reps.empty())
      return false;
    for (const auto &rep : reps) {
      const auto *source = rep.kind == StepValue::Kind::Ref ? entity(rep.ref) : nullptr;
      if (!source || source->type != "IFCSHAPEREPRESENTATION" ||
          upperAscii(stringValue(argAt(*source, 2)).value_or("")) != "SEGMENT")
        return false;
      const auto items = asList(argAt(*source, 3));
      if (items.empty())
        return false;
      for (const auto &item : items) {
        if (item.kind != StepValue::Kind::Ref || !segments.contains(item.ref))
          return false;
      }
    }
    return true;
  }

  std::optional<glm::dvec3> directTerrainAnchor(const Entity &shape) const {
    for (const auto rep : refList(argAt(shape, 2))) {
      const auto *source = entity(rep);
      if (!source || source->type != "IFCSHAPEREPRESENTATION")
        continue;
      for (const auto id : refList(argAt(*source, 3))) {
        const auto group = groupsByItem_.find(id);
        if (group != groupsByItem_.end() && !group->second.empty() &&
            entity(id)->type == "IFCTRIANGULATEDIRREGULARNETWORK")
          return glm::dvec3(group->second.front().localOrigin);
      }
    }
    return std::nullopt;
  }

  // Keep the survey offset in project coordinates for the BIM readout. A
  // float world transform at a multi-million-metre northing can collapse an
  // entire signal head. Revision/federation imports require the source frame.
  void chooseSurveyDisplayOrigin(bool hasAlignment) {
    if (revision_ || recovery_ != SurfaceRecovery::Display)
      return;
    if (!hasAlignment && !hasTerrain_)
      return;
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const auto &product = entities_.at(id);
      const auto shapeId = firstRef(product, 6);
      const auto *shape = shapeId ? entity(*shapeId) : nullptr;
      if (!shape || shape->type != "IFCPRODUCTDEFINITIONSHAPE")
        continue;
      const auto placementId = firstRef(product, 5);
      const auto *placement = placementId ? entity(*placementId) : nullptr;
      const auto anchor = hasTerrain_ ? directTerrainAnchor(*shape) : std::nullopt;
      if (!anchor && (!hasAlignment || !placement || placement->type != "IFCLINEARPLACEMENT"))
        continue;
      const auto transform = placementId ? semanticLocalPlacement(*placementId)
                                         : std::optional{glm::dmat4(1.0)};
      if (!transform)
        continue;
      // The product placement can already cancel a projected local origin.
      const auto p = *transform * glm::dvec4(anchor.value_or(glm::dvec3(0)), 1.0);
      const auto extent = std::max(std::abs(p.x), std::abs(p.y));
      if (!std::isfinite(extent) ||
          extent * unitScale_ * std::numeric_limits<float>::epsilon() < .001 ||
          extent > std::numeric_limits<float>::max())
        continue;
      auto &metadata = model_.georeferenceMetadata;
      metadata.hasSourceUpAxis = true;
      metadata.sourceUpAxis = "Z";
      metadata.hasCoordinateOffset = true;
      metadata.coordinateOffset = glm::vec3(p.x, p.y, 0.f);
      metadata.coordinateOffsetSource = anchor ? "IFC terrain display origin"
                                               : "IFC alignment display origin";
      return;
    }
  }

  void appendProductElements() {
    const auto designSegments = alignmentDesignSegments();
    chooseSurveyDisplayOrigin(!designSegments.empty());
    const double scale = model_.unitMetadata.effectiveImportScale;
    const glm::dmat4 semanticUnitTransform =
        glm::dmat4(container::geometry::zUpForwardYToRendererAxes()) *
        glm::scale(glm::dmat4(1.0), glm::dvec3(scale)) *
        glm::translate(glm::dmat4(1.0), -model_.georeferenceMetadata.coordinateOffset);
    const glm::mat4 unitTransform(semanticUnitTransform);
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const Entity *product = entity(id);
      if (!product)
        continue;
      appendSemanticProduct(*product, semanticUnitTransform);
      if (product->args.kind != StepValue::Kind::List || product->args.list.size() < 7u) {
        continue;
      }

      const auto rememberMissingSpace = [&](std::string reason) {
        if (product->type != "IFCSPACE") return;
        const auto metadata = productMetadata(*product);
        model_.spacesWithoutDrawableGeometry.push_back({metadata.guid, metadata.sourceId,
            metadata.displayName, metadata.storeyId, metadata.storeyName,
            std::move(reason), ambiguousStoreyProducts_.contains(product->id)});
      };
      const auto placementRef = firstRef(*product, 5);
      const auto representationRef = firstRef(*product, 6);
      if (!representationRef.has_value()) {
        rememberMissingSpace("No IFC space representation");
        continue;
      }
      const Entity *representation = entity(*representationRef);
      if (representation == nullptr ||
          representation->type != "IFCPRODUCTDEFINITIONSHAPE") {
        rememberMissingSpace("Unsupported IFC space representation");
        continue;
      }

      if (product->type == "IFCALIGNMENTSEGMENT" &&
          isAlignmentDesignOnly(*representation, designSegments))
        continue;
      std::vector<GeometryInstance> instances;
      const ProductMetadata metadata = productMetadata(*product);
      if (isOpening(*product)) {
        continue;
      }
      auto &report = model_.importReport;
      ++report.sourceProductCount;
      const auto resolved = placementRef ? localPlacement(*placementRef) : glm::mat4(1);
      if (!resolved) {
        ++report.skippedProductCount;
        reportGeometryIssue(*placementRef, product,
                            "Cannot resolve linear placement or its Cartesian fallback");
        continue;
      }
      const glm::mat4 placement = *resolved;
      const auto precise = model_.georeferenceMetadata.hasCoordinateOffset && placementRef
                               ? semanticLocalPlacement(*placementRef) : std::nullopt;
      const size_t warningStart = report.diagnostics.size();
      // Traverse with product identity so unsupported mapped shapes stay
      // attributable.
      const bool meshBody = collectGeometryInstances(
          *representationRef, glm::mat4(1.0f), instances, product);
      const size_t elementStart = model_.elements.size();
      auto solidInstances = instances;
      std::erase_if(solidInstances, [&](const auto &instance) {
        return !canUseAsSolid(instance);
      });
      const bool voided =
          appendVoidedProductElement(*product, placement, solidInstances,
                                     metadata, unitTransform) ||
          appendKernelVoidedProduct(*product, placement, solidInstances,
                                    metadata, unitTransform);
      if (!voided && openingsByHostProduct_.contains(product->id))
        reportGeometryIssue(
            product->id, product,
            "Opening subtraction is unsupported for this host or opening");
      // Drawing a 2D wall profile as a horizontal polyline projects it
      // outside the wall. Keep standalone drawings, 3D service axes and
      // fallback linework if an opening removed the entire body.
      const bool hideDraftingCurves = recovery_ == SurfaceRecovery::Display &&
          meshBody && (!voided || model_.elements.size() != elementStart);
      for (const auto &instance : instances) {
        if (hideDraftingCurves && instance.draftingCurve)
          continue;
        const auto groups = instance.contextualGroup
                                ? std::span(instance.contextualGroup, 1)
                                : std::span<const MeshGroup>(
                                      groupsByItem_.at(instance.geometryId));
        const uint32_t surfaceOccurrence = groups.size() > 1 ? nextSurfaceOccurrenceId_++ : 0;
        for (const auto &group : groups) {
          if (voided && !instance.contextualGroup && canUseAsSolid(group))
            continue;
          container::geometry::dotbim::Element element{};
          element.meshId = group.meshId;
          element.geometryKind = group.geometryKind;
          element.surfaceOccurrenceId = surfaceOccurrence;
          element.hasAuthoredCurveWidth = group.hasAuthoredCurveWidth;
          auto origin = group.localOrigin;
          if (model_.georeferenceMetadata.hasCoordinateOffset) {
            // Cancel both the survey and mesh origins before float conversion.
            const auto frame = semanticUnitTransform *
                precise.value_or(glm::dmat4(placement)) * glm::dmat4(instance.transform);
            element.transform = glm::mat4(glm::translate(frame, glm::dvec3(origin)));
            origin = glm::vec3(0.f);
          } else {
            element.transform = unitTransform * placement * instance.transform;
          }
          element.color = group.geometryKind == dotbim::GeometryKind::Mesh
                              ? group.color
                              : instance.curveColor.value_or(group.color);
          element.type = product->type;
          applyProductMetadata(element, metadata);
          if (element.serviceRouteDiscipline != dotbim::ServiceRouteDiscipline::None &&
              element.geometryKind == dotbim::GeometryKind::Curves &&
              instance.authoredServiceAxis) {
            element.authoredServiceRouteSegmentPoints =
                authoredServiceAxisSegments(instance.geometryId);
          }
          appendDrawable(std::move(element), instance.transform, origin);
        }
      }
      if (model_.elements.size() == elementStart) {
        rememberMissingSpace("No drawable IFC space geometry produced");
        ++report.skippedProductCount;
        if (report.diagnostics.size() == warningStart)
          reportGeometryIssue(*representationRef, product,
                              "No drawable geometry produced");
      } else {
        ++report.importedProductCount;
        if (report.diagnostics.size() != warningStart)
          ++report.partialProductCount;
      }
    }
  }

  void appendSemanticProduct(const Entity &product, const glm::dmat4 &unitTransform) {
    static const std::unordered_set<std::string_view> navigationTypes{
        "IFCPROJECT", "IFCSITE", "IFCBUILDING", "IFCBUILDINGSTOREY", "IFCSPACE",
        "IFCWALL", "IFCWALLSTANDARDCASE", "IFCWALLELEMENTEDCASE", "IFCSLAB",
        "IFCSLABSTANDARDCASE", "IFCSLABELEMENTEDCASE", "IFCDOOR",
        "IFCDOORSTANDARDCASE", "IFCOPENINGELEMENT", "IFCOPENINGSTANDARDCASE"};
    if (!semanticRelationshipProducts_.contains(product.id) &&
        !navigationTypes.contains(product.type)) {
      const auto representationRef = firstRef(product, 6);
      const auto *representation = representationRef ? entity(*representationRef) : nullptr;
      if (!representation || representation->type != "IFCPRODUCTDEFINITIONSHAPE")
        return;
    }

    dotbim::SemanticProduct semantic{
        .sourceId = fallbackRefValue(product.id),
        .guid = stringValue(argAt(product, 0)).value_or(""),
        .type = product.type,
        .name = stringValue(argAt(product, 2)).value_or("")};
    if (const auto placementRef = firstRef(product, 5)) {
      if (const auto placement = semanticLocalPlacement(*placementRef)) {
        const auto transform = unitTransform * *placement;
        if (finiteSemanticTranslation(transform)) {
          semantic.transform = transform;
          semantic.hasPlacement = true;
        }
      }
    }
    if (semantic.hasPlacement && isOpening(product))
      openingsWithSemanticPlacement_.emplace_back(product.id,
                                                  model_.semanticProducts.size());
    if (revision_) {
      auto metadata = productMetadata(product);
      const auto *placement = argAt(product, 5);
      const bool hasRepresentation = firstRef(product, 6).has_value();
      const bool expectsGeometry = hasRepresentation &&
          !isOpening(product);
      revision_->products.push_back({product.id, std::move(metadata.objectType),
          std::move(metadata.storeyName), std::move(metadata.materialName),
          std::move(metadata.properties), (!placement || placement->kind == StepValue::Kind::Omitted) &&
              hasRepresentation, expectsGeometry});
    }
    model_.semanticProducts.push_back(std::move(semantic));
  }

  struct OpeningAperture {
    const Entity *uniqueShape{};
    bool referenceOnly{};
  };

  OpeningAperture openingAperture(const Entity &opening) const {
    if (!isOpening(opening)) return {};
    const auto representationRef = firstRef(opening, 6);
    const auto *representation = representationRef ? entity(*representationRef) : nullptr;
    if (!representation || representation->type != "IFCPRODUCTDEFINITIONSHAPE")
      return {};

    const Entity *body = nullptr, *reference = nullptr;
    size_t count = 0;
    for (const auto &rep : asList(argAt(*representation, 2))) {
      if (rep.kind != StepValue::Kind::Ref) continue;
      const auto *shape = entity(rep.ref);
      if (!shape || shape->type != "IFCSHAPEREPRESENTATION") continue;
      const auto identifier = upperAscii(stringValue(argAt(*shape, 1)).value_or(""));
      if (identifier == "BODY") body = shape;
      else if (identifier == "REFERENCE") reference = shape;
      else continue;
      ++count;
    }
    return {count == 1 ? (body ? body : reference) : nullptr, reference && !body};
  }

  std::optional<dotbim::SemanticBounds>
  openingRendererBounds(const Entity &opening,
                        const glm::dmat4 &rendererFromOpening) {
    const auto *aperture = openingAperture(opening).uniqueShape;
    if (!aperture) return std::nullopt;

    std::vector<GeometryInstance> instances;
    collectGeometryInstances(aperture->id, glm::mat4(1.0f), instances, nullptr,
                             RepresentationUse::OpeningCutter);
    std::erase_if(instances, [&](const auto &instance) {
      return !canUseAsSolid(instance);
    });
    if (instances.size() != 1)
      return std::nullopt;
    const auto &instance = instances.front();
    const auto rendererFromCutter = rendererFromOpening * glm::dmat4(instance.transform);
    const auto determinant = glm::determinant(glm::dmat3(rendererFromCutter));
    if (!std::isfinite(determinant) || determinant == 0.0) return std::nullopt;
    const double infinity = std::numeric_limits<double>::infinity();
    dotbim::SemanticBounds bounds{glm::dvec3(infinity), glm::dvec3(-infinity)};
    const auto includePoint = [&](const glm::dvec3 &localPoint) {
      const glm::dvec3 point(rendererFromCutter * glm::dvec4(localPoint, 1.0));
      for (int axis = 0; axis < 3; ++axis)
        if (!std::isfinite(point[axis])) return false;
      bounds.minimum = glm::min(bounds.minimum, point);
      bounds.maximum = glm::max(bounds.maximum, point);
      return true;
    };

    if (const auto box = boxSolidsByItem_.find(instance.geometryId);
        box != boxSolidsByItem_.end()) {
      for (const auto &corner : boxCorners(box->second))
        if (!includePoint(glm::dvec3(corner))) return std::nullopt;
    } else {
      const auto solid = evaluateSolid(instance.geometryId);
      if (!solid || solid->IsEmpty()) return std::nullopt;
      const auto mesh = solid->GetMeshGL64();
      for (size_t i = 0; i < mesh.vertProperties.size(); i += mesh.numProp) {
        if (i % (4096u * mesh.numProp) == 0) checkCancellation();
        if (!includePoint({mesh.vertProperties[i], mesh.vertProperties[i + 1],
                           mesh.vertProperties[i + 2]}))
          return std::nullopt;
      }
    }
    for (int axis = 0; axis < 3; ++axis)
      if (!(bounds.minimum[axis] < bounds.maximum[axis])) return std::nullopt;
    return bounds;
  }

  void appendSemanticOpeningBounds() {
    // Process after choosing the drawable rows. Any meshes introduced by the
    // representation walk are unreferenced and compacted out of the model.
    for (const auto &[id, index] : openingsWithSemanticPlacement_) {
      checkCancellation();
      auto &product = model_.semanticProducts[index];
      product.rendererBounds = openingRendererBounds(*entity(id), product.transform);
    }
  }

  void compactDrawableGeometry() {
    std::unordered_set<uint32_t> referenced;
    for (const auto &element : model_.elements) {
      checkCancellation();
      referenced.insert(element.meshId);
    }
    size_t indexCount = 0;
    const auto countIndices = [&](const auto &ranges) {
      for (const auto &range : ranges) {
        checkCancellation();
        if (referenced.contains(range.meshId))
          indexCount += range.indexCount;
      }
    };
    countIndices(model_.meshRanges);
    countIndices(model_.nativeCurveRanges);
    countIndices(model_.nativePointRanges);
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    vertices.reserve(std::min(model_.vertices.size(), indexCount));
    indices.reserve(indexCount);
    const uint32_t missing = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> remap(model_.vertices.size(), missing);
    const auto compactRanges = [&](auto &sourceRanges) {
      auto ranges = std::exchange(sourceRanges, {});
      sourceRanges.reserve(ranges.size());
      for (auto range : ranges) {
        checkCancellation();
        if (!referenced.contains(range.meshId))
          continue;
        const size_t start = range.firstIndex;
        range.firstIndex = static_cast<uint32_t>(indices.size());
        for (size_t i = start; i < start + range.indexCount; ++i) {
          if ((i - start) % 4096u == 0u)
            checkCancellation();
          const auto original = model_.indices[i];
          if (remap[original] == missing) {
            remap[original] = static_cast<uint32_t>(vertices.size());
            vertices.push_back(model_.vertices[original]);
          }
          indices.push_back(remap[original]);
        }
        sourceRanges.push_back(range);
      }
    };
    compactRanges(model_.meshRanges);
    compactRanges(model_.nativeCurveRanges);
    compactRanges(model_.nativePointRanges);
    // The source representative can live in a discarded range. Use the
    // first remaining render vertex in that topology class as its identity.
    std::vector<uint32_t> topologyIds;
    if (!model_.topologyVertexIds.empty()) {
      std::unordered_map<uint32_t, uint32_t> remainingRepresentatives;
      for (size_t original = 0; original < model_.topologyVertexIds.size(); ++original) {
        if (original % 4096u == 0u) checkCancellation();
        const uint32_t vertex = remap[original];
        const uint32_t source = model_.topologyVertexIds[original];
        if (vertex == missing || source == missing) continue;
        const auto representative = remainingRepresentatives.try_emplace(
            source, remap[source] != missing ? remap[source] : vertex).first;
        if (representative->second == vertex) continue;
        if (vertex >= topologyIds.size()) topologyIds.resize(size_t(vertex) + 1, missing);
        topologyIds[vertex] = representative->second;
      }
    }
    model_.vertices = std::move(vertices);
    model_.indices = std::move(indices);
    model_.topologyVertexIds = std::move(topologyIds);
  }

  void appendFallbackElements() {
    if (!model_.elements.empty() ||
        model_.importReport.sourceProductCount != 0) {
      return;
    }

    const glm::mat4 transform = importUnitTransform();
    for (const auto id : sortedEntityIds_) {
      checkCancellation();
      const auto groupIt = groupsByItem_.find(id);
      if (groupIt == groupsByItem_.end()) {
        continue;
      }
      const uint32_t surfaceOccurrence =
          groupIt->second.size() > 1 ? nextSurfaceOccurrenceId_++ : 0;
      for (const auto &group : groupIt->second) {
        container::geometry::dotbim::Element element{};
        element.meshId = group.meshId;
        element.geometryKind = group.geometryKind;
        element.surfaceOccurrenceId = surfaceOccurrence;
        element.hasAuthoredCurveWidth = group.hasAuthoredCurveWidth;
        element.transform = transform;
        element.color = group.color;
        element.type = entity(id)->type;
        element.sourceId = "#" + std::to_string(id);
        element.isRepresentationOnly = true;
        appendDrawable(std::move(element), glm::mat4(1.0f), group.localOrigin);
      }
    }
  }

  std::unordered_map<uint32_t, Entity> entities_;
  std::vector<uint32_t> sortedEntityIds_{};
  std::vector<uint32_t> alignmentIds_{};
  bool hasTerrain_{};
  float importScale_{1.0f};
  std::stop_token stop_;
  ProfileSchema profileSchema_{};
  SurfaceRecovery recovery_;
  RevisionSourceEvidence *revision_{};
  LengthUnitMetadata unitMetadata_{};
  float unitScale_{1.0f};
  uint32_t nextMeshId_{1};
  uint32_t nextSurfaceOccurrenceId_{1};
  Model model_{};
  mutable std::unordered_map<uint32_t, glm::vec3> pointCache_{};
  mutable std::unordered_map<uint32_t, glm::vec3> directionCache_{};
  mutable std::unordered_map<uint32_t, glm::mat4> axisPlacementCache_{};
  mutable std::unordered_map<uint32_t, glm::mat4> localPlacementCache_{};
  mutable std::unordered_map<uint32_t, std::optional<glm::dmat4>> semanticPlacementCache_;
  std::unordered_set<uint32_t> semanticRelationshipProducts_;
  std::unordered_map<uint32_t, glm::vec4> styleColorByItem_{};
  std::unordered_map<uint32_t, std::optional<glm::vec4>>
      styleColorByReference_{};
  std::unordered_map<uint32_t, ItemCurveStyle> curveStyleByItem_{};
  std::unordered_map<uint32_t, CurveStyleReference> layerCurveStyleByItem_{};
  std::unordered_map<uint32_t, detail::IfcCurveStroke> curveStrokesByStyle_{};
  std::unordered_map<uint32_t, std::vector<glm::vec4>> faceColorsByFaceSet_{};
  std::unordered_map<uint32_t, std::vector<MeshGroup>> groupsByItem_{};
  // Node-owned groups keep GeometryInstance references valid as the map grows.
  std::map<std::tuple<uint32_t, CurveStrokeStyles, std::vector<uint32_t>,
                      std::vector<uint32_t>>,
           std::pair<std::optional<MeshGroup>, std::string>>
      contextualGeometry_{};
  std::unordered_map<uint32_t, bool> sectionedCurveDependencies_{};
  std::unordered_map<uint32_t, manifold::Manifold> solidCache_{};
  std::unordered_map<uint32_t, double> displayPrecisions_{};
  // A shape can fail as a solid yet still have its own drawable diagnostics.
  std::unordered_map<uint32_t, std::shared_ptr<const std::string>> solidErrors_{};
  std::unordered_map<uint32_t, std::string> conversionErrors_{};
  std::unordered_map<uint32_t, std::string> faceBasedSurfaceErrors_{};
  std::unordered_map<uint32_t, glm::vec4> solidColors_{};
  std::unordered_set<uint64_t> diagnosedItems_{};
  std::unordered_map<uint32_t, BoxSolid> boxSolidsByItem_{};
  std::unordered_map<uint32_t, std::vector<uint32_t>> openingsByHostProduct_{};
  std::unordered_map<uint32_t, uint32_t> hostByOpeningProduct_{};
  std::vector<std::pair<uint32_t, size_t>> openingsWithSemanticPlacement_;
  std::unordered_map<uint32_t, StoreyMetadata> storeyByProduct_{};
  std::unordered_set<uint32_t> ambiguousStoreyProducts_{};
  std::unordered_map<uint32_t, SemanticMaterialMetadata> materialByProduct_{};
  std::unordered_map<uint32_t, ProductMetadata> semanticPropertiesByProduct_{};
};

} // namespace

detail::SemanticStep detail::ReadSemanticStep(std::string_view text,
                                                   RetainSemanticStepEntity retain,
                                                   std::stop_token stop) {
  return readSemanticStep(text, retain, stop);
}

Model LoadFromStep(std::string_view stepText, float importScale,
                   std::stop_token stop, SurfaceRecovery recovery) {
  container::util::checkModelImportCancellation(stop);
  return IfcModelBuilder(parseEntities(stepText, stop), importScale, stop,
                        profileSchema(stepText, stop), recovery).build();
}

Model LoadRevisionFromStep(std::string_view stepText, RevisionSourceEvidence &evidence,
                           std::stop_token stop, SurfaceRecovery recovery) {
  container::util::checkModelImportCancellation(stop);
  RevisionSourceEvidence captured;
  auto model = IfcModelBuilder(parseEntities(stepText, stop), 1.0f, stop,
                               profileSchema(stepText, stop), recovery, &captured).build();
  evidence = std::move(captured);
  return model;
}

Model LoadFromFile(const std::filesystem::path &path, float importScale,
                   std::stop_token stop, util::ContentFingerprint* sourceFingerprint,
                   SurfaceRecovery recovery) {
  container::util::checkModelImportCancellation(stop);
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    throw std::runtime_error("failed to open IFC file: " +
                             container::util::pathToUtf8(path));
  }
  const auto text = bim_import::readText(file, stop);
  auto model = LoadFromStep(text, importScale, stop, recovery);
  if (sourceFingerprint) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    *sourceFingerprint = util::FingerprintContent({bytes, text.size()}, stop);
  }
  return model;
}

} // namespace container::geometry::ifc
