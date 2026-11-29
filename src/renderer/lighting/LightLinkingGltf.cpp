#include "Container/renderer/lighting/LightLinkingGltf.h"
#include "Container/utility/Platform.h"

#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace container::renderer {
namespace {

using Value = tinygltf::Value;
using Object = Value::Object;
using Array = Value::Array;

constexpr auto kCollections = "containerLightLinking";
constexpr auto kMembership = "containerLightReceiverCollections";
constexpr auto kEmitterCollection = "containerLightReceiverCollection";

[[noreturn]] void invalid(std::string_view detail) {
  throw std::invalid_argument("glTF light linking: " + std::string(detail));
}

const Value* find(const Value& parent, const char* name) {
  if (!parent.IsObject()) return nullptr;
  const auto& object = parent.Get<Object>();
  const auto entry = object.find(name);
  return entry != object.end() ? &entry->second : nullptr;
}

const Value& required(const Value& parent, const char* name) {
  if (const auto* value = find(parent, name)) return *value;
  invalid(std::string("missing ") + name);
}

uint32_t unsignedId(const Value& value) {
  if (!value.IsNumber()) invalid("expected an integer ID");
  const double number = value.GetNumberAsDouble();
  if (!std::isfinite(number) || number < 0.0 ||
      number > std::numeric_limits<uint32_t>::max() || std::floor(number) != number)
    invalid("ID is outside the unsigned 32-bit integer range");
  return static_cast<uint32_t>(number);
}

Value encodeId(uint32_t id) {
  return id <= std::numeric_limits<int>::max() ? Value(static_cast<int>(id)) :
                                              Value(static_cast<double>(id));
}

const Array& array(const Value& value) {
  if (!value.IsArray()) invalid("expected an array");
  return value.Get<Array>();
}

const std::string& nonemptyString(const Value& value) {
  if (!value.IsString()) invalid("expected a string");
  const auto& string = value.Get<std::string>();
  if (string.empty() || string.find('\0') != std::string::npos)
    invalid("expected a nonempty string without NUL bytes");
  return string;
}

void validateElement(std::string_view element) {
  if ((!element.starts_with("guid:") || element.size() == 5) &&
      (!element.starts_with("source:") || element.size() == 7))
    invalid("a BIM element must have a guid: or source: identifier");
  if (element.find('\0') != std::string_view::npos)
    invalid("BIM element identifiers must not contain NUL bytes");
}

std::filesystem::path documentPath(const std::string& document,
                                   const std::filesystem::path& gltfPath) {
  if (document.empty() || document.find('\0') != std::string::npos)
    invalid("a BIM document path must not be empty or contain NUL bytes");
  auto path = container::util::pathFromUtf8(document);
  if (path.is_absolute()) return path.lexically_normal();
  if (path.has_root_path()) invalid("ambiguous relative BIM document path");
  // Keep a reference to the document without opening any path from metadata.
  return (std::filesystem::absolute(gltfPath).parent_path() / path).lexically_normal();
}

std::string relativeDocument(const std::string& document,
                             const std::filesystem::path& output) {
  const auto path = documentPath(document, output);
  auto relative = path.lexically_relative(std::filesystem::absolute(output).parent_path().lexically_normal());
  if (relative.empty()) relative = path;
  const auto utf8 = relative.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

template<class Owner>
void setExtra(Owner& owner, const char* name, Value value = {}) {
  const bool remove = value.Type() == tinygltf::NULL_TYPE;
  if (!owner.extras.IsObject()) {
    if (remove) return;
    if (owner.extras.Type() != tinygltf::NULL_TYPE)
      invalid("cannot add light linking fields to non-object extras");
    owner.extras = Value(Object{});
  }
  auto& extras = owner.extras.template Get<Object>();
  if (remove) {
    if (extras.erase(name) == 0) return;
  } else {
    extras.insert_or_assign(name, std::move(value));
  }
  owner.extras_json_string.clear();
}

} // namespace

bool hasGltfLightReceiverMetadata(const tinygltf::Model& model) {
  return find(model.extras, kCollections) != nullptr;
}

LightReceiverCollectionId readGltfEmitterReceiverCollection(const tinygltf::Node& node) {
  const auto* value = find(node.extras, kEmitterCollection);
  return value ? unsignedId(*value) : kAllLightReceivers;
}

std::vector<LightReceiverCollection> readGltfLightReceiverCollections(
    const tinygltf::Model& model, const std::filesystem::path& sourcePath) {
  std::vector<LightReceiverCollection> result;
  std::map<LightReceiverCollectionId, size_t> collectionIndices;
  if (const auto* root = find(model.extras, kCollections)) {
    if (unsignedId(required(*root, "version")) != 1) invalid("unsupported version");
    for (const auto& entry : array(required(*root, "collections"))) {
      const auto id = unsignedId(required(entry, "id"));
      if (id == kAllLightReceivers || !collectionIndices.emplace(id, result.size()).second)
        invalid("collection ID must be positive and unique");
      auto& collection = result.emplace_back(id, nonemptyString(required(entry, "name")),
                                             std::vector<LightReceiverMember>{});
      if (const auto* bimMembers = find(entry, "bimMembers")) {
        std::set<std::pair<std::string, std::string>> seen;
        for (const auto& member : array(*bimMembers)) {
          const auto& element = nonemptyString(required(member, "element"));
          validateElement(element);
          auto document = container::util::pathToUtf8(
              documentPath(nonemptyString(required(member, "document")), sourcePath));
          if (!seen.emplace(document, element).second) continue;
          collection.members.push_back({LightReceiverKind::BimElement, 0,
                                        std::move(document), element});
        }
      }
    }
  }
  for (uint32_t index = 0; index < model.nodes.size(); ++index) {
    const auto& node = model.nodes[index];
    if (const auto* membership = find(node.extras, kMembership)) {
      std::set<LightReceiverCollectionId> seen;
      for (const auto& idValue : array(*membership)) {
        const auto id = unsignedId(idValue);
        const auto entry = collectionIndices.find(id);
        if (entry == collectionIndices.end()) invalid("node refers to an unknown receiver collection");
        if (seen.insert(id).second)
          result[entry->second].members.push_back({LightReceiverKind::SourceNode, index});
      }
    }
    const auto emitter = readGltfEmitterReceiverCollection(node);
    if (emitter != kAllLightReceivers && !collectionIndices.contains(emitter))
      invalid("light refers to an unknown receiver collection");
  }
  return result;
}

void writeGltfLightReceiverCollections(
    tinygltf::Model& model, std::span<const LightReceiverCollection> collections,
    std::span<const int32_t> runtimeToSource, const std::filesystem::path& destination) {
  if (runtimeToSource.size() > model.nodes.size()) invalid("invalid runtime-to-export node map");
  std::map<uint32_t, std::vector<uint32_t>> sourceNodes;
  for (uint32_t index = 0; index < runtimeToSource.size(); ++index) {
    if (runtimeToSource[index] >= 0)
      sourceNodes[static_cast<uint32_t>(runtimeToSource[index])].push_back(index);
  }
  std::map<uint32_t, std::set<LightReceiverCollectionId>> membership;
  std::set<LightReceiverCollectionId> ids;
  Array output;
  for (const auto& collection : collections) {
    if (collection.id == kAllLightReceivers || !ids.insert(collection.id).second)
      invalid("collection ID must be positive and unique");
    if (collection.name.empty() || collection.name.find('\0') != std::string::npos)
      invalid("collection name must not be empty or contain NUL bytes");
    Array bimMembers;
    std::set<std::pair<std::string, std::string>> seenBim;
    for (const auto& member : collection.members) {
      switch (member.kind) {
      case LightReceiverKind::BimElement: {
        validateElement(member.bimElement);
        auto document = relativeDocument(member.bimDocument, destination);
        if (seenBim.emplace(document, member.bimElement).second)
          bimMembers.emplace_back(Object{{"document", Value(std::move(document))},
                                         {"element", Value(member.bimElement)}});
        break;
      }
      case LightReceiverKind::SourceNode: {
        const auto found = sourceNodes.find(member.nodeIndex);
        if (found != sourceNodes.end())
          for (const auto index : found->second) membership[index].insert(collection.id);
        break;
      }
      case LightReceiverKind::RuntimeNode:
        if (member.nodeIndex < runtimeToSource.size()) membership[member.nodeIndex].insert(collection.id);
        break;
      }
    }
    output.emplace_back(Object{{"id", encodeId(collection.id)}, {"name", Value(collection.name)},
                               {"bimMembers", Value(std::move(bimMembers))}});
  }
  for (const auto& node : model.nodes) {
    const auto id = readGltfEmitterReceiverCollection(node);
    if (id != kAllLightReceivers && !ids.contains(id))
      invalid("light refers to an unknown receiver collection");
  }
  if (output.empty()) {
    setExtra(model, kCollections);
  } else {
    setExtra(model, kCollections,
             Value(Object{{"version", Value(1)}, {"collections", Value(std::move(output))}}));
  }
  for (uint32_t index = 0; index < model.nodes.size(); ++index) {
    const auto entry = membership.find(index);
    if (entry == membership.end()) {
      setExtra(model.nodes[index], kMembership);
    } else {
      Array collectionsForNode;
      for (const auto id : entry->second) collectionsForNode.push_back(encodeId(id));
      setExtra(model.nodes[index], kMembership, Value(std::move(collectionsForNode)));
    }
  }
}

void setGltfEmitterReceiverCollection(tinygltf::Node& node, LightReceiverCollectionId id) {
  setExtra(node, kEmitterCollection, id == kAllLightReceivers ? Value{} : encodeId(id));
}

} // namespace container::renderer
