#pragma once

#include "Container/utility/BimTakeoff.h"
#include "IfcSemanticValues.h"

#include <array>
#include <cmath>

// Resolve authored STEP units for both quantity takeoff and IDS. Geometry
// import scales and viewer display settings do not describe these values.
namespace container::geometry::ifc::detail::measures {

using namespace semantic;
using util::BimQuantityKind;

struct Dimension {
  BimQuantityKind kind;
  std::string_view entity, unitType, siName, canonicalUnit;
  int power;
};

inline constexpr Dimension dimensions[]{
    {BimQuantityKind::Length, "IFCQUANTITYLENGTH", "LENGTHUNIT", "METRE", "m", 1},
    {BimQuantityKind::Area, "IFCQUANTITYAREA", "AREAUNIT", "SQUARE_METRE", "m2", 2},
    {BimQuantityKind::Volume, "IFCQUANTITYVOLUME", "VOLUMEUNIT", "CUBIC_METRE", "m3", 3},
    {BimQuantityKind::Count, "IFCQUANTITYCOUNT", {}, {}, "count", 0}};

inline const Dimension* geometricDimension(std::string_view type) {
  if (type == "IFCPOSITIVELENGTHMEASURE" || type == "IFCNONNEGATIVELENGTHMEASURE")
    type = "IFCLENGTHMEASURE";
  for (const auto& dimension : dimensions)
    if (dimension.power && quantityDataType(dimension.entity) == type)
      return &dimension;
  return nullptr;
}

inline bool retainUnit(std::string_view type) {
  return type == "IFCUNITASSIGNMENT" || type == "IFCDIMENSIONALEXPONENTS" ||
         type == "IFCCONVERSIONBASEDUNITWITHOFFSET" || type.ends_with("UNIT");
}

inline const Entity* lookup(const SemanticStep& source, const StepValue* reference) {
  if (!reference || reference->kind != Kind::Ref)
    return nullptr;
  const auto it = source.entities.find(reference->ref);
  return it == source.entities.end() ? nullptr : &it->second;
}

inline std::string label(const Entity& row, size_t index) {
  return stringValue(arg(row, index)).value_or("");
}

inline bool enumerated(const StepValue* value, std::string_view name) {
  return value && value->kind == Kind::Enum && value->text == name;
}

// Only '$' can omit an optional attribute. '*' denotes a derived attribute.
inline bool unsetOptional(const StepValue* value) {
  return omitted(value) && value->text != "*";
}

// Recheck the retained token. The geometry reader also accepts C number
// spellings and can round a tiny nonzero exponent down to zero.
inline std::optional<double> scalar(const StepValue* value, bool allowNegative = false) {
  if (!value || value->kind != Kind::Number)
    return {};
  std::string_view text = value->text;
  if (text.starts_with('+')) {
    text.remove_prefix(1);
    if (text.starts_with('-')) return {};
  }
  double number{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
  if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(number) ||
      (!allowNegative && number < 0))
    return {};
  return number;
}

struct Unit {
  std::string name;
  double factor{};
  std::string diagnostic;
};

inline Unit siUnit(const Entity& row, const Dimension& dimension) {
  struct Prefix {
    std::string_view name, symbol;
    int exponent;
  };
  static constexpr Prefix prefixes[]{
      {"EXA", "E", 18}, {"PETA", "P", 15}, {"TERA", "T", 12}, {"GIGA", "G", 9},
      {"MEGA", "M", 6}, {"KILO", "k", 3}, {"HECTO", "h", 2}, {"DECA", "da", 1},
      {"DECI", "d", -1}, {"CENTI", "c", -2}, {"MILLI", "m", -3}, {"MICRO", "µ", -6},
      {"NANO", "n", -9}, {"PICO", "p", -12}, {"FEMTO", "f", -15}, {"ATTO", "a", -18}};
  const auto* prefix = arg(row, 2);
  const auto* name = arg(row, 3);
  if (row.args.list.size() != 4 || !omitted(arg(row, 0)) || arg(row, 0)->text != "*" ||
      (prefix && prefix->text.size() > kMaxStringBytes) || (name && name->text.size() > kMaxStringBytes))
    return {"#" + std::to_string(row.id), 0, "Invalid IFC SI unit"};
  const std::string raw = (prefix && !unsetOptional(prefix) ? prefix->text + " " : "") +
      (name ? name->text : "#" + std::to_string(row.id));
  if (!enumerated(name, dimension.siName))
    return {raw, 0, "Incompatible IFC SI unit"};
  const std::string suffix(dimension.canonicalUnit);
  if (unsetOptional(prefix))
    return {suffix, 1};
  for (const auto& entry : prefixes)
    if (enumerated(prefix, entry.name))
      return {std::string(entry.symbol) + suffix, std::pow(10., entry.exponent * dimension.power)};
  return {raw, 0, "Unsupported IFC SI prefix"};
}

inline Unit unitFor(const SemanticStep& source, const StepValue* ref, const Dimension& dimension,
                    const auto& visit, int depth = 0) {
  visit();
  const auto* row = lookup(source, ref);
  const std::string id = ref && ref->kind == Kind::Ref ? "#" + std::to_string(ref->ref) : "";
  if (!row)
    return {id, 0, "Missing or invalid IFC unit reference"};
  if (depth >= 16)
    return {id, 0, "Cyclic or excessively nested IFC unit conversion"};
  if (!dimension.power || !enumerated(arg(*row, 1), dimension.unitType)) {
    auto name = label(*row, 2);
    if (row->type == "IFCSIUNIT")
      for (const auto& actual : dimensions)
        if (actual.power && enumerated(arg(*row, 1), actual.unitType))
          name = siUnit(*row, actual).name;
    return {name.empty() ? id : name, 0, "Incompatible IFC unit dimension"};
  }
  if (row->type == "IFCSIUNIT")
    return siUnit(*row, dimension);
  const auto name = label(*row, 2);
  if (row->type != "IFCCONVERSIONBASEDUNIT" || name.empty() || row->args.list.size() != 4)
    return {name.empty() ? id : name, 0, "Unsupported IFC unit"};
  visit();
  const auto* powers = lookup(source, arg(*row, 0));
  if (!powers || powers->type != "IFCDIMENSIONALEXPONENTS" || powers->args.list.size() != 7)
    return {name, 0, "Missing IFC conversion unit dimensions"};
  for (size_t i = 0; i < 7; ++i) {
    const auto& exponent = powers->args.list[i];
    if (exponent.text.find_first_of(".eE") != std::string::npos ||
        scalar(&exponent) != (i == 0 ? dimension.power : 0))
      return {name, 0, "Incompatible IFC conversion unit dimensions"};
  }
  visit();
  const auto* measure = lookup(source, arg(*row, 3));
  if (!measure || measure->type != "IFCMEASUREWITHUNIT" || measure->args.list.size() != 2)
    return {name, 0, "Missing IFC conversion factor"};
  const auto* factor = arg(*measure, 0);
  if (!factor || factor->kind != Kind::List || factor->list.size() != 1 ||
      (factor->text != "IFCREAL" && geometricDimension(factor->text) != &dimension))
    return {name, 0, "Incompatible IFC conversion factor datatype"};
  const auto base = unitFor(source, arg(*measure, 1), dimension, visit, depth + 1);
  if (!base.diagnostic.empty())
    return {name, 0, base.diagnostic};
  const double scale = scalar(&factor->list.front()).value_or(0) * base.factor;
  if (!(scale > 0) || !std::isfinite(scale))
    return {name, 0, "Invalid IFC conversion factor"};
  return {name, scale};
}

inline Unit projectUnit(const SemanticStep& source, const Entity* project, const Dimension& dimension,
                        const auto& visit) {
  const auto* assignment = project ? lookup(source, arg(*project, 8)) : nullptr;
  const auto* units = assignment && assignment->type == "IFCUNITASSIGNMENT" && assignment->args.list.size() == 1
      ? arg(*assignment, 0) : nullptr;
  if (!units || units->kind != Kind::List || !units->text.empty())
    return {{}, 0, "Missing IFC project unit assignment"};
  const StepValue* selected{};
  for (const auto& ref : units->list) {
    visit();
    const auto* row = lookup(source, &ref);
    if (!row)
      return {{}, 0, "Unresolved IFC project unit assignment"};
    if (!enumerated(arg(*row, 1), dimension.unitType))
      continue;
    if (selected)
      return {{}, 0, "Ambiguous IFC project " + std::string(dimension.unitType)};
    selected = &ref;
  }
  if (!selected)
    return {{}, 0, "Missing IFC project " + std::string(dimension.unitType)};
  return unitFor(source, selected, dimension, visit);
}

// Observe the projects during the caller's first pass. Resolve each default
// at most once, and never substitute it for an invalid explicit reference.
class ProjectUnits {
 public:
  void observe(const Entity& row) {
    if (row.type == "IFCPROJECT") {
      ambiguous_ |= project_ != nullptr;
      project_ = &row;
    }
  }

  Unit resolve(const SemanticStep& source, const StepValue* reference, const Dimension& dimension,
               const auto& visit) {
    if (!unsetOptional(reference))
      return unitFor(source, reference, dimension, visit);
    if (!dimension.power)
      return {"count", 1};
    if (ambiguous_)
      return {{}, 0, "Ambiguous IFC project unit assignments"};
    auto& unit = defaults_[dimension.power];
    if (!unit)
      unit = projectUnit(source, project_, dimension, visit);
    return *unit;
  }

 private:
  const Entity* project_{};
  bool ambiguous_{};
  std::array<std::optional<Unit>, 4> defaults_;
};

} // namespace container::geometry::ifc::detail::measures
