#include "Container/utility/BimIdsIfcModel.h"

#include "Container/utility/ModelImportCancellation.h"
#include "IfcSemanticValues.h"

#include <algorithm>
#include <array>
#include <istream>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace container::util::ids {
namespace {

using geometry::ifc::detail::Entity;
using geometry::ifc::detail::IdsEntityLayout;
using geometry::ifc::detail::SemanticStep;
using geometry::ifc::detail::StepValue;
using geometry::ifc::detail::semantic::Kind;
using geometry::ifc::detail::semantic::appendRefs;
using geometry::ifc::detail::semantic::appendSetSelect;
using geometry::ifc::detail::semantic::arg;
using geometry::ifc::detail::semantic::entityLayout;
using geometry::ifc::detail::semantic::omitted;
using geometry::ifc::detail::semantic::quantityDataType;
using geometry::ifc::detail::semantic::schemaIndex;
using geometry::ifc::detail::semantic::stringValue;

constexpr size_t kMaxIfcBytes = 128u * 1024u * 1024u;
constexpr size_t kMaxModelTextBytes = 128u * 1024u * 1024u;
constexpr size_t kMaxPropertyVisits = 8'000'000;

bool retainEntity(std::string_view schema, std::string_view entity) {
  const auto index = schemaIndex(schema);
  if (!index)
    throw std::runtime_error("Unsupported IFC schema for IDS validation");
  return entityLayout(entity, *index) || entity.starts_with("IFCPROPERTY") ||
         entity.starts_with("IFCQUANTITY") || entity == "IFCELEMENTQUANTITY" ||
         entity == "IFCPHYSICALCOMPLEXQUANTITY" || entity == "IFCRELDEFINESBYTYPE" ||
         entity == "IFCRELDEFINESBYPROPERTIES";
}

struct PredefinedType {
  std::string value;
  bool userDefined{};
  bool complete{true};
};

PredefinedType predefinedType(const Entity& entity, const IdsEntityLayout& layout) {
  if (layout.predefinedType < 0)
    return {};
  const auto* value = arg(entity, layout.predefinedType);
  if (omitted(value))
    return {};
  if (!value || value->kind != Kind::Enum || value->text.empty())
    return {.complete = false};
  if (value->text != "USERDEFINED")
    return {.value = value->text};
  if (layout.customType >= 0) {
    const auto* custom = arg(entity, layout.customType);
    if (!omitted(custom)) {
      const auto decoded = stringValue(custom);
      if (!decoded)
        return {.userDefined = true, .complete = false};
      if (!decoded->empty())
        return {*decoded, true};
    }
  }
  return {"USERDEFINED", true};
}

void scalarProperty(ModelProperty& property, const StepValue* nominal, const StepValue* unit) {
  if (omitted(nominal)) {
    property.presence = PropertyPresence::Empty;
    return;
  }
  if (!nominal || nominal->kind != Kind::List || nominal->list.size() != 1 ||
      !nominal->text.starts_with("IFC") || nominal->text.size() > 128)
    return;
  property.dataType = nominal->text;
  const auto& value = nominal->list.front();
  const bool logical = property.dataType == "IFCBOOLEAN" || property.dataType == "IFCLOGICAL";
  const bool numeric = property.dataType == "IFCINTEGER" || property.dataType == "IFCREAL" ||
                       property.dataType == "IFCNUMBER" || property.dataType.ends_with("MEASURE");
  const bool textual = property.dataType == "IFCLABEL" || property.dataType == "IFCTEXT" ||
                       property.dataType == "IFCIDENTIFIER" || property.dataType == "IFCDATE" ||
                       property.dataType == "IFCDATETIME" || property.dataType == "IFCTIME" ||
                       property.dataType == "IFCDURATION";
  if (value.kind == Kind::Omitted) {
    property.presence = PropertyPresence::Empty;
    return;
  }
  if (value.kind == Kind::String && !numeric && !logical) {
    if (const auto text = stringValue(&value)) {
      property.value = *text;
      property.presence = text->empty() ? PropertyPresence::Empty : PropertyPresence::Value;
    }
  } else if (value.kind == Kind::Number && !textual && !logical && value.text.size() <= 128 &&
             (property.dataType != "IFCINTEGER" || value.text.find_first_of(".Ee") == std::string::npos) &&
             (omitted(unit) || unit == nullptr)) {
    property.value = value.text;
    property.presence = PropertyPresence::Value;
  } else if (value.kind == Kind::Enum && logical) {
    if (value.text == "T" || value.text == "F") {
      property.value = value.text == "T" ? "true" : "false";
      property.presence = PropertyPresence::Value;
    } else if (value.text == "U" && property.dataType == "IFCLOGICAL") {
      property.presence = PropertyPresence::Empty;
    }
  }
}

struct PropertySet {
  std::vector<ModelProperty> properties;
  bool complete{true};
};

struct Relations {
  std::vector<uint32_t> occurrenceSets;
  std::optional<uint32_t> assignedType;
  bool propertiesComplete{true};
  bool assignedTypeComplete{true};
};

class ModelBuilder {
public:
  ModelBuilder(const SemanticStep& source, size_t schema, std::stop_token stop)
      : source_(source), schema_(schema), stop_(stop) {}

  void build(ModelSource& model) {
    for (const auto& row : geometry::ifc::detail::idsEntityLayouts)
      if (row.schemas[schema_].predefinedType != -2)
        model.supportedEntities.emplace_back(row.entity);
    std::vector<uint32_t> products;
    for (const auto& [id, entity] : source_.entities) {
      checkModelImportCancellation(stop_);
      if (entityLayout(entity.type, schema_))
        products.push_back(id);
      else if (entity.type == "IFCRELDEFINESBYTYPE" || entity.type == "IFCRELDEFINESBYPROPERTIES")
        model.complete &= indexRelation(entity);
    }
    if (products.size() > kMaxIdsModelElements)
      throw std::runtime_error("The IFC model exceeds the IDS object limit");
    std::ranges::sort(products);
    model.elements.reserve(products.size());
    for (const auto id : products) {
      checkModelImportCancellation(stop_);
      model.elements.push_back(makeElement(source_.entities.at(id)));
    }
  }

private:
  const Entity* entity(uint32_t id) const {
    const auto it = source_.entities.find(id);
    return it == source_.entities.end() ? nullptr : &it->second;
  }

  bool indexRelation(const Entity& relation) {
    std::vector<uint32_t> products;
    bool complete = true;
    appendRefs(arg(relation, 4), products, complete);
    if (!complete || products.empty())
      return false;
    if (relation.type == "IFCRELDEFINESBYTYPE") {
      const auto* value = arg(relation, 5);
      const Entity* type = value && value->kind == Kind::Ref ? entity(value->ref) : nullptr;
      const auto* layout = type ? entityLayout(type->type, schema_) : nullptr;
      for (const auto product : products) {
        checkModelImportCancellation(stop_);
        if (const auto* target = entity(product); !target || !entityLayout(target->type, schema_))
          continue;
        auto& assigned = relations_[product];
        if (!layout || !layout->typeObject ||
            (assigned.assignedType && *assigned.assignedType != type->id))
          assigned.assignedTypeComplete = false;
        else
          assigned.assignedType = type->id;
      }
      return true;
    }
    std::vector<uint32_t> sets;
    appendSetSelect(arg(relation, 5), sets, complete);
    for (const auto product : products) {
      checkModelImportCancellation(stop_);
      if (const auto* target = entity(product); !target || !entityLayout(target->type, schema_))
        continue;
      auto& assigned = relations_[product];
      assigned.propertiesComplete &= complete;
      visitProperties(sets.size());
      assigned.occurrenceSets.insert(assigned.occurrenceSets.end(), sets.begin(), sets.end());
    }
    return true;
  }

  const PropertySet& propertySet(uint32_t id) {
    auto [it, inserted] = propertySets_.try_emplace(id);
    auto& set = it->second;
    if (!inserted)
      return set;
    const auto* definition = entity(id);
    if (!definition || (definition->type != "IFCPROPERTYSET" && definition->type != "IFCELEMENTQUANTITY")) {
      set.complete = false;
      return set;
    }
    const auto name = stringValue(arg(*definition, 2));
    if (!name || name->empty()) {
      set.complete = false;
      return set;
    }
    std::vector<uint32_t> refs;
    appendRefs(arg(*definition, definition->type == "IFCPROPERTYSET" ? 4 : 5), refs, set.complete);
    for (auto ref : refs) {
      checkModelImportCancellation(stop_);
      const auto* leaf = entity(ref);
      const auto leafName = leaf ? stringValue(arg(*leaf, 0)) : std::nullopt;
      if (!leafName || leafName->empty()) {
        set.complete = false;
        continue;
      }
      ModelProperty property{.propertySet = *name, .name = *leafName, .presence = PropertyPresence::Unsupported};
      if (leaf->type == "IFCPROPERTYSINGLEVALUE") {
        scalarProperty(property, arg(*leaf, 2), arg(*leaf, 3));
      } else if (leaf->type == "IFCPROPERTYENUMERATEDVALUE") {
        const auto* values = arg(*leaf, 2);
        if (omitted(values) || (values && values->kind == Kind::List && values->list.empty()))
          property.presence = PropertyPresence::Empty;
        else if (values && values->kind == Kind::List && values->list.size() == 1)
          scalarProperty(property, &values->list.front(), nullptr);
      } else if (const auto type = quantityDataType(leaf->type); !type.empty()) {
        property.dataType = type;
        if (const auto* value = arg(*leaf, 3); value && value->kind == Kind::Number && value->text.size() <= 128) {
          property.value = value->text;
          property.presence = PropertyPresence::Value;
        }
      }
      consumeText(property.propertySet.size() + property.name.size() + property.value.size() + property.dataType.size());
      set.properties.push_back(std::move(property));
    }
    return set;
  }

  using Properties = std::map<std::pair<std::string_view, std::string_view>, const ModelProperty*>;

  Properties propertyTier(const std::vector<uint32_t>& refs, bool& complete) {
    Properties result;
    for (const auto id : refs) {
      checkModelImportCancellation(stop_);
      const auto& set = propertySet(id);
      complete &= set.complete;
      visitProperties(set.properties.size());
      for (const auto& property : set.properties) {
        const auto key = std::pair<std::string_view, std::string_view>{property.propertySet, property.name};
        auto [it, inserted] = result.emplace(key, &property);
        if (!inserted && it->second &&
            (it->second->value != property.value || it->second->dataType != property.dataType ||
             it->second->presence != property.presence))
          it->second = nullptr;
      }
    }
    return result;
  }

  void visitProperties(size_t count) {
    if (count > kMaxPropertyVisits - propertyVisits_)
      throw std::runtime_error("The IFC model exceeds the IDS property processing limit");
    propertyVisits_ += count;
  }

  void collectTypeSets(const Entity& entity, const IdsEntityLayout& layout,
                       std::vector<uint32_t>& out, bool& complete) {
    if (layout.propertySets < 0)
      return;
    const auto* values = arg(entity, layout.propertySets);
    if (!omitted(values))
      appendRefs(values, out, complete);
  }

  ModelElement makeElement(const Entity& entity) {
    const auto& layout = *entityLayout(entity.type, schema_);
    ModelElement result{.guid = stringValue(arg(entity, 0)).value_or(""),
                        .sourceId = "#" + std::to_string(entity.id),
                        .name = stringValue(arg(entity, 2)).value_or(""),
                        .entity = entity.type};
    auto pred = predefinedType(entity, layout);
    std::vector<uint32_t> inheritedSets;
    std::vector<uint32_t> ownSets;
    collectTypeSets(entity, layout, ownSets, result.propertiesComplete);
    if (const auto it = relations_.find(entity.id); it != relations_.end()) {
      const auto& relations = it->second;
      ownSets.insert(ownSets.end(), relations.occurrenceSets.begin(), relations.occurrenceSets.end());
      result.propertiesComplete &= relations.propertiesComplete && relations.assignedTypeComplete;
      if (!relations.assignedTypeComplete) {
        pred.complete = false;
      } else if (relations.assignedType) {
        const auto& type = source_.entities.at(*relations.assignedType);
        const auto& typeLayout = *entityLayout(type.type, schema_);
        collectTypeSets(type, typeLayout, inheritedSets, result.propertiesComplete);
        auto inherited = predefinedType(type, typeLayout);
        if (!inherited.complete || (!inherited.value.empty() && inherited.value != "NOTDEFINED"))
          pred = std::move(inherited);
      }
    }
    result.predefinedType = std::move(pred.value);
    result.predefinedUserDefined = pred.userDefined;
    result.predefinedTypeComplete = pred.complete;

    auto properties = propertyTier(inheritedSets, result.propertiesComplete);
    const auto ownProperties = propertyTier(ownSets, result.propertiesComplete);
    for (const auto& [key, property] : ownProperties)
      properties.insert_or_assign(key, property);
    if (properties.size() > kMaxIdsModelProperties - propertyCount_)
      throw std::runtime_error("The IFC model exceeds the IDS property count limit");
    propertyCount_ += properties.size();
    result.properties.reserve(properties.size());
    for (const auto& [key, property] : properties) {
      checkModelImportCancellation(stop_);
      if (property) {
        consumeText(property->propertySet.size() + property->name.size() + property->value.size() + property->dataType.size());
        result.properties.push_back(*property);
      } else {
        consumeText(key.first.size() + key.second.size());
        result.properties.push_back({.propertySet = std::string(key.first), .name = std::string(key.second),
                                     .presence = PropertyPresence::Unsupported});
      }
    }
    consumeText(result.guid.size() + result.sourceId.size() + result.name.size() + result.entity.size() + result.predefinedType.size());
    return result;
  }

  void consumeText(size_t bytes) {
    if (bytes > kMaxModelTextBytes - copiedText_)
      throw std::runtime_error("The IFC model exceeds the IDS metadata text limit");
    copiedText_ += bytes;
  }

  const SemanticStep& source_;
  size_t schema_{};
  std::stop_token stop_;
  std::unordered_map<uint32_t, Relations> relations_;
  std::unordered_map<uint32_t, PropertySet> propertySets_;
  size_t propertyCount_{};
  size_t propertyVisits_{};
  size_t copiedText_{};
};

} // namespace

ModelSource LoadIfcModel(const std::filesystem::path& path,
                         std::optional<ContentFingerprint> expected,
                         std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (expected && expected->byteSize > kMaxIfcBytes)
    throw std::runtime_error("The IFC source exceeds the 128 MiB IDS input limit");
  std::string step;
  const auto fingerprint = FingerprintFileWhileReading(path, [&](std::istream& input) {
    input.exceptions(std::ios::badbit);
    std::array<char, 64 * 1024> buffer;
    do {
      checkModelImportCancellation(stop);
      input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const auto count = static_cast<size_t>(input.gcount());
      if (count > kMaxIfcBytes - step.size())
        throw std::runtime_error("The IFC source exceeds the 128 MiB IDS input limit");
      if (expected && step.size() + count > expected->byteSize)
        throw std::runtime_error("The IFC source changed since it was loaded");
      step.append(buffer.data(), count);
    } while (input);
  }, stop);
  if (expected && fingerprint != *expected)
    throw std::runtime_error("The IFC source changed since it was loaded");
  const auto source = geometry::ifc::detail::ReadSemanticStep(step, retainEntity, stop);
  const auto schema = schemaIndex(source.schema);
  if (!schema)
    throw std::runtime_error("Unsupported IFC schema for IDS validation");
  constexpr std::array names{"IFC2X3", "IFC4", "IFC4X3_ADD2"};
  ModelSource model{.path = path, .fingerprint = fingerprint, .ifcVersion = names[*schema]};
  ModelBuilder(source, *schema, stop).build(model);
  return model;
}

} // namespace container::util::ids
