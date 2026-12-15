#include "Container/geometry/IfcTessellatedLoader.h"

#include "Container/utility/ModelImportCancellation.h"
#include "IfcMeasureUnits.h"

#include <cmath>
#include <map>
#include <set>
#include <stdexcept>

namespace container::geometry::ifc {
namespace {

using detail::Entity;
using detail::SemanticStep;
using detail::StepValue;
using namespace detail::semantic;
using namespace detail::measures;
using util::IfcQuantityProduct;
using util::IfcScalarQuantity;

bool retain(std::string_view schema, std::string_view type) {
  const auto index = schemaIndex(schema);
  if (!index)
    throw std::runtime_error("Unsupported IFC schema for quantity takeoff");
  return entityLayout(type, *index) || type == "IFCRELDEFINESBYPROPERTIES" ||
      type == "IFCRELDEFINESBYTYPE" || type == "IFCRELCONTAINEDINSPATIALSTRUCTURE" ||
      type == "IFCELEMENTQUANTITY" || type == "IFCPHYSICALCOMPLEXQUANTITY" ||
      type.starts_with("IFCQUANTITY") || retainUnit(type);
}

// The shared schema table covers all IfcObjectDefinition descendants. Types,
// contexts, groups, controls, processes, resources and actors are not products.
bool occurrence(std::string_view type, size_t schema) {
  const auto* layout = entityLayout(type, schema);
  if (!layout || layout->typeObject || type.ends_with("RESOURCE") || type.ends_with("SYSTEM"))
    return false;
  static constexpr std::string_view other[]{
      "IFCACTIONREQUEST", "IFCACTOR", "IFCASSET", "IFCCONDITION", "IFCCONDITIONCRITERION",
      "IFCCONTEXT", "IFCCONTROL", "IFCCOSTITEM", "IFCCOSTSCHEDULE", "IFCDISTRIBUTIONCIRCUIT",
      "IFCELECTRICALCIRCUIT", "IFCEQUIPMENTSTANDARD", "IFCEVENT", "IFCFURNITURESTANDARD",
      "IFCGROUP", "IFCINVENTORY", "IFCMOVE", "IFCOBJECT", "IFCOBJECTDEFINITION", "IFCOCCUPANT",
      "IFCORDERACTION", "IFCPERFORMANCEHISTORY", "IFCPERMIT", "IFCPROCEDURE", "IFCPROCESS",
      "IFCPROJECT", "IFCPROJECTLIBRARY", "IFCPROJECTORDER", "IFCPROJECTORDERRECORD",
      "IFCSCHEDULETIMECONTROL", "IFCSERVICELIFE", "IFCSPACEPROGRAM", "IFCSTRUCTURALANALYSISMODEL",
      "IFCSTRUCTURALLOADCASE", "IFCSTRUCTURALLOADGROUP", "IFCSTRUCTURALRESULTGROUP", "IFCTASK",
      "IFCTIMESERIESSCHEDULE", "IFCWORKCALENDAR", "IFCWORKCONTROL", "IFCWORKPLAN",
      "IFCWORKSCHEDULE", "IFCZONE"};
  return std::ranges::find(other, type) == std::end(other);
}

// Keep the browser's dotted path convention without conflating a literal
// set called A.B with the complex quantity B in set A.
std::string pathSegment(const Entity& row, size_t index) {
  std::string result;
  for (const char c : label(row, index)) {
    if (c == '.' || c == '\\')
      result += '\\';
    result += c;
  }
  return result;
}

struct Links {
  std::set<uint32_t> sets;
  std::set<uint32_t> types;
  std::set<uint32_t> storeys;
};

class Reader {
  using Names = std::set<std::pair<std::string, std::string>>;

 public:
  Reader(const SemanticStep& source, size_t schema, std::stop_token stop)
      : source_(source), schema_(schema), stop_(stop) {}

  std::vector<IfcQuantityProduct> products() {
    std::map<uint32_t, Links> products;
    for (const auto& [id, entity] : source_.entities) {
      util::checkModelImportCancellation(stop_);
      units_.observe(entity);
      if (occurrence(entity.type, schema_)) {
        products.try_emplace(id);
      }
    }
    indexRelations(products);
    std::vector<IfcQuantityProduct> result;
    result.reserve(products.size());
    for (const auto& [id, links] : products) {
      util::checkModelImportCancellation(stop_);
      const auto& row = source_.entities.at(id);
      IfcQuantityProduct product{.sourceId = "#" + std::to_string(id), .guid = label(row, 0),
          .ifcClass = row.type, .type = label(row, 4), .name = label(row, 2)};
      if (links.storeys.size() == 1)
        product.storey = label(source_.entities.at(*links.storeys.begin()), 2);
      Names direct;
      for (const auto set : links.sets)
        append(product, set, links.types.empty() ? nullptr : &direct);
      addType(product, links.types, direct);
      // The cutter and spatial hierarchy are not extra unquantified walls.
      // Keep explicitly quantified containers and represented spaces.
      if (product.quantities.empty() &&
          (row.type == "IFCOPENINGELEMENT" || row.type == "IFCOPENINGSTANDARDCASE" ||
           (omitted(arg(row, 6)) && (row.type == "IFCBUILDINGSTOREY" || row.type == "IFCBUILDING" ||
            row.type == "IFCSITE" || row.type == "IFCSPACE" || row.type == "IFCSPATIALZONE"))))
        continue;
      result.push_back(std::move(product));
    }
    return result;
  }

 private:
  // Bound expansion of shared sets and nested references independently of
  // file length. As in the IDS reader, never publish a partial traversal.
  void visit() {
    util::checkModelImportCancellation(stop_);
    if (++visits_ > 8'000'000)
      throw std::runtime_error("IFC quantity relationship expansion limit exceeded");
  }

  void indexRelations(std::map<uint32_t, Links>& products) {
    for (const auto& [id, relation] : source_.entities) {
      util::checkModelImportCancellation(stop_);
      const bool properties = relation.type == "IFCRELDEFINESBYPROPERTIES";
      const bool typing = relation.type == "IFCRELDEFINESBYTYPE";
      if (!properties && !typing && relation.type != "IFCRELCONTAINEDINSPATIALSTRUCTURE")
        continue;
      const auto* related = arg(relation, 4);
      if (!related || related->kind != Kind::List)
        continue;
      const auto* target = arg(relation, 5);
      const auto* parent = lookup(source_, target);
      std::vector<uint32_t> sets;
      if (properties) {
        bool complete = true;
        appendSetSelect(target, sets, complete);
        std::erase_if(sets, [&](uint32_t ref) {
          const auto it = source_.entities.find(ref);
          return it == source_.entities.end() || it->second.type != "IFCELEMENTQUANTITY";
        });
      }
      for (const auto& ref : related->list) {
        visit();
        const auto it = products.find(ref.ref);
        if (it == products.end())
          continue;
        auto& links = it->second;
        if (properties) {
          for (const auto set : sets) {
            visit();
            links.sets.insert(set);
          }
        } else if (typing && parent) {
          const auto* layout = entityLayout(parent->type, schema_);
          if (layout && layout->typeObject)
            links.types.insert(parent->id);
        } else if (parent && parent->type == "IFCBUILDINGSTOREY") {
          links.storeys.insert(parent->id);
        }
      }
    }
  }

  void addType(IfcQuantityProduct& product, const std::set<uint32_t>& types, const Names& direct) {
    if (types.empty())
      return;
    if (types.size() > 1)
      throw std::runtime_error("Ambiguous IFC type assignment for " + product.sourceId);
    const auto& type = source_.entities.at(*types.begin());
    if (auto name = label(type, 2); !name.empty())
      product.type = std::move(name);

    const auto index = entityLayout(type.type, schema_)->propertySets;
    const auto* refs = index < 0 ? nullptr : arg(type, index);
    if (!refs || refs->kind != Kind::List)
      return;
    // Preserve duplicates within a tier for ambiguity reporting.
    const auto firstInherited = product.quantities.size();
    for (const auto& ref : refs->list) {
      visit();
      if (const auto* row = lookup(source_, &ref); row && row->type == "IFCELEMENTQUANTITY")
        append(product, row->id);
    }
    auto& all = product.quantities;
    all.erase(std::remove_if(all.begin() + firstInherited, all.end(), [&](const auto& q) {
      return direct.contains({q.set, q.name});
    }), all.end());
  }

  void append(IfcQuantityProduct& product, uint32_t setId, Names* direct = nullptr) {
    visit();
    const auto& set = source_.entities.at(setId);
    const auto path = pathSegment(set, 2);
    if (path.empty())
      throw std::runtime_error("Missing or invalid IFC quantity set name #" + std::to_string(setId));
    appendList(product, arg(set, 5), path, 0, direct);
  }

  void appendList(IfcQuantityProduct& product, const StepValue* list, const std::string& path,
                  size_t depth, Names* direct) {
    if (!list || list->kind != Kind::List)
      throw std::runtime_error("Invalid IFC quantity list in " + path);
    for (const auto& ref : list->list) {
      visit();
      const auto* row = lookup(source_, &ref);
      if (!row)
        throw std::runtime_error("Missing IFC quantity reference in " + path);
      // An occurrence overrides its type by name, even if its own measure
      // is invalid or outside the supported scalar dimensions.
      if (direct)
        direct->emplace(path, label(*row, 0));
      if (row->type == "IFCPHYSICALCOMPLEXQUANTITY") {
        const auto name = pathSegment(*row, 0);
        if (name.empty() || depth >= 64 || !visiting_.insert(row->id).second)
          throw std::runtime_error("Invalid, cyclic or excessively nested IFC quantity in " + path);
        appendList(product, arg(*row, 2), path + "." + name, depth + 1, direct);
        visiting_.erase(row->id);
      } else if (const auto dimension = std::ranges::find(dimensions, row->type, &Dimension::entity);
                 dimension != std::end(dimensions)) {
        product.quantities.push_back(quantity(*row, path, *dimension));
      }
    }
  }

  IfcScalarQuantity quantity(const Entity& row, const std::string& path, const Dimension& dimension) {
    const auto* ref = arg(row, 2);
    const auto* value = arg(row, 3);
    const bool explicitUnit = !unsetOptional(ref);
    const auto unit = units_.resolve(source_, ref, dimension, [this] { visit(); });
    IfcScalarQuantity result{.set = path, .name = label(row, 0), .kind = dimension.kind,
        .datatype = std::string(quantityDataType(row.type)), .originalValue = value && !omitted(value) ? value->text : "$",
        .originalUnit = unit.name, .explicitUnit = explicitUnit};
    if (result.name.empty())
      throw std::runtime_error("Missing or invalid IFC quantity name in " + path);
    const auto number = scalar(value);
    if (!number || (schema_ == 2 && !dimension.power && std::trunc(*number) != *number))
      result.diagnostic = "Invalid or missing " + result.datatype + " value";
    else if (!unit.diagnostic.empty())
      result.diagnostic = unit.diagnostic;
    else if (const double canonical = *number * unit.factor;
             !std::isfinite(canonical) || (canonical == 0 && *number != 0))
      result.diagnostic = "Canonical IFC quantity is out of range";
    else
      result.canonicalValue = canonical;
    return result;
  }

  const SemanticStep& source_;
  size_t schema_;
  std::stop_token stop_;
  ProjectUnits units_;
  std::set<uint32_t> visiting_;
  size_t visits_{};
};

} // namespace

std::vector<IfcQuantityProduct> LoadQuantityProductsFromStep(std::string_view stepText, std::stop_token stop) {
  const auto source = detail::ReadSemanticStep(stepText, retain, stop);
  const auto schema = schemaIndex(source.schema);
  if (!schema)
    throw std::runtime_error("Unsupported IFC schema for quantity takeoff");
  return Reader(source, *schema, stop).products();
}

} // namespace container::geometry::ifc
