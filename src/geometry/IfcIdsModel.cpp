#include "Container/utility/BimIdsIfcModel.h"

#include "Container/utility/ModelImportCancellation.h"
#include "IfcIdsEntityLayout.h"
#include "IfcStepTypes.h"

#include <algorithm>
#include <array>
#include <charconv>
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
using Kind = StepValue::Kind;

constexpr size_t kMaxIfcBytes = 128u * 1024u * 1024u;
constexpr size_t kMaxStringBytes = 64u * 1024u;
constexpr size_t kMaxModelTextBytes = 128u * 1024u * 1024u;
constexpr size_t kMaxPropertyVisits = 8'000'000;

std::optional<size_t> schemaIndex(std::string_view schema) {
  if (schema == "IFC2X3" || schema == "IFC2X3_TC1")
    return 0;
  if (schema == "IFC4" || schema == "IFC4_ADD2_TC1")
    return 1;
  if (schema == "IFC4X3_ADD2")
    return 2;
  return std::nullopt;
}

const IdsEntityLayout* entityLayout(std::string_view name, size_t schema) {
  const auto& rows = geometry::ifc::detail::idsEntityLayouts;
  const auto it = std::ranges::lower_bound(rows, name, {}, &geometry::ifc::detail::IdsEntityLayoutRow::entity);
  if (it == std::end(rows) || it->entity != name || it->schemas[schema].predefinedType == -2)
    return nullptr;
  return &it->schemas[schema];
}

bool retainEntity(std::string_view schema, std::string_view entity) {
  const auto index = schemaIndex(schema);
  if (!index)
    throw std::runtime_error("Unsupported IFC schema for IDS validation");
  return entityLayout(entity, *index) || entity.starts_with("IFCPROPERTY") ||
         entity.starts_with("IFCQUANTITY") || entity == "IFCELEMENTQUANTITY" ||
         entity == "IFCPHYSICALCOMPLEXQUANTITY" || entity == "IFCRELDEFINESBYTYPE" ||
         entity == "IFCRELDEFINESBYPROPERTIES";
}

const StepValue* arg(const Entity& entity, size_t index) {
  return index < entity.args.list.size() ? &entity.args.list[index] : nullptr;
}

bool omitted(const StepValue* arg) {
  return arg && arg->kind == Kind::Omitted;
}

bool appendCodePoint(std::string& text, uint32_t point) {
  if (!point || point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff))
    return false;
  if (point < 0x80) {
    text.push_back(static_cast<char>(point));
    return true;
  }
  const unsigned bytes = point < 0x800 ? 2 : point < 0x10000 ? 3 : 4;
  constexpr std::array prefix{0, 0, 0xc0, 0xe0, 0xf0};
  text.push_back(static_cast<char>(prefix[bytes] | (point >> (6 * (bytes - 1)))));
  for (unsigned i = bytes - 1; i > 0; --i)
    text.push_back(static_cast<char>(0x80 | ((point >> (6 * (i - 1))) & 0x3f)));
  return true;
}

std::optional<uint32_t> hexCode(std::string_view text) {
  uint32_t code{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), code, 16);
  if (error != std::errc{} || end != text.data() + text.size())
    return std::nullopt;
  return code;
}

bool appendHexString(std::string& decoded, std::string_view encoded, size_t width) {
  if (encoded.empty() || encoded.size() % width)
    return false;
  while (!encoded.empty()) {
    auto code = hexCode(encoded.substr(0, width));
    encoded.remove_prefix(width);
    if (!code)
      return false;
    if (width == 4 && *code >= 0xd800 && *code <= 0xdbff) {
      if (encoded.size() < width)
        return false;
      const auto low = hexCode(encoded.substr(0, width));
      if (!low || *low < 0xdc00 || *low > 0xdfff)
        return false;
      encoded.remove_prefix(width);
      code = 0x10000 + ((*code - 0xd800) << 10) + (*low - 0xdc00);
    }
    if (!appendCodePoint(decoded, *code))
      return false;
  }
  return true;
}

bool validUtf8(std::string_view text) {
  while (!text.empty()) {
    const auto head = static_cast<unsigned char>(text.front());
    if (!head)
      return false;
    if (head < 0x80) {
      text.remove_prefix(1);
      continue;
    }
    const size_t count = head >= 0xc2 && head <= 0xdf ? 2 :
                         head >= 0xe0 && head <= 0xef ? 3 :
                         head >= 0xf0 && head <= 0xf4 ? 4 : 0;
    if (!count || count > text.size())
      return false;
    uint32_t code = head & (0x7f >> count);
    for (size_t i = 1; i < count; ++i) {
      const auto continuation = static_cast<unsigned char>(text[i]);
      if ((continuation & 0xc0) != 0x80)
        return false;
      code = (code << 6) | (continuation & 0x3f);
    }
    constexpr std::array minValue{0, 0, 0x80, 0x800, 0x10000};
    if (code < static_cast<uint32_t>(minValue[count]) || code > 0x10ffff ||
        (code >= 0xd800 && code <= 0xdfff))
      return false;
    text.remove_prefix(count);
  }
  return true;
}

// Preserve original case and decode STEP escapes before evaluating strings.
std::optional<std::string> stringValue(const StepValue* value) {
  if (!value || value->kind != Kind::String || value->text.size() > kMaxStringBytes)
    return std::nullopt;
  std::string_view text(value->text);
  if (text.find('\\') == std::string_view::npos)
    return validUtf8(text) ? std::optional{value->text} : std::nullopt;
  std::string result;
  while (!text.empty()) {
    const size_t marker = text.find('\\');
    result += text.substr(0, marker);
    if (marker == std::string_view::npos)
      break;
    text.remove_prefix(marker);
    if (text.starts_with("\\\\")) {
      result.push_back('\\');
      text.remove_prefix(2);
    } else if (text.starts_with("\\X2\\") || text.starts_with("\\X4\\")) {
      const size_t width = text[2] == '2' ? 4 : 8;
      const size_t end = text.find("\\X0\\", 4);
      if (end == std::string_view::npos || !appendHexString(result, text.substr(4, end - 4), width))
        return std::nullopt;
      text.remove_prefix(end + 4);
    } else if (text.starts_with("\\X\\") && text.size() >= 5) {
      const auto point = hexCode(text.substr(3, 2));
      if (!point || !appendCodePoint(result, *point))
        return std::nullopt;
      text.remove_prefix(5);
    } else if (text.starts_with("\\PA\\")) {
      text.remove_prefix(4);
    } else if (text.starts_with("\\S\\") && text.size() >= 4 && static_cast<unsigned char>(text[3]) < 0x80) {
      if (!appendCodePoint(result, static_cast<unsigned char>(text[3]) + 128u))
        return std::nullopt;
      text.remove_prefix(4);
    } else {
      return std::nullopt;
    }
  }
  return validUtf8(result) ? std::optional{std::move(result)} : std::nullopt;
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

void appendRefs(const StepValue* value, std::vector<uint32_t>& refs, bool& complete) {
  if (!value || value->kind != Kind::List || !value->text.empty()) {
    complete = false;
    return;
  }
  for (const auto& ref : value->list) {
    if (ref.kind == Kind::Ref && ref.ref)
      refs.push_back(ref.ref);
    else
      complete = false;
  }
}

void appendSetSelect(const StepValue* value, std::vector<uint32_t>& refs, bool& complete) {
  if (value && value->kind == Kind::Ref && value->ref) {
    refs.push_back(value->ref);
  } else if (value && value->kind == Kind::List && value->text == "IFCPROPERTYSETDEFINITIONSET" &&
             value->list.size() == 1) {
    appendRefs(&value->list.front(), refs, complete);
  } else {
    complete = false;
  }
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

std::string_view quantityDataType(std::string_view entity) {
  constexpr std::pair<std::string_view, std::string_view> types[] = {
      {"IFCQUANTITYAREA", "IFCAREAMEASURE"}, {"IFCQUANTITYCOUNT", "IFCCOUNTMEASURE"},
      {"IFCQUANTITYLENGTH", "IFCLENGTHMEASURE"}, {"IFCQUANTITYNUMBER", "IFCNUMERICMEASURE"},
      {"IFCQUANTITYTIME", "IFCTIMEMEASURE"}, {"IFCQUANTITYVOLUME", "IFCVOLUMEMEASURE"},
      {"IFCQUANTITYWEIGHT", "IFCMASSMEASURE"}};
  const auto type = std::ranges::find(types, entity, &std::pair<std::string_view, std::string_view>::first);
  return type == std::end(types) ? std::string_view{} : type->second;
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
