#include "Container/geometry/GltfAuthoredLod.h"
#include "Container/utility/ModelImportCancellation.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <climits>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace container::geometry::gltf {
namespace {

using container::util::checkModelImportCancellation;
using Json = nlohmann::json;
using Value = tinygltf::Value;

constexpr char kCoverage[] = "MSFT_screencoverage";
constexpr size_t maxLodReferences = 1'000'000;

[[noreturn]] void invalid(std::string_view context, std::string_view reason) {
  throw std::invalid_argument("glTF MSFT_lod " + std::string(context) + ": " + std::string(reason));
}

void checkIteration(const std::stop_token& stop, size_t cursor) {
  if (cursor % 1024 == 0) checkModelImportCancellation(stop);
}

void validateDistinct(std::span<const uint32_t> ids) {
  if (ids.size() < 2) return;
  std::vector<uint32_t> sorted(ids.begin(), ids.end());
  std::ranges::sort(sorted);
  if (std::ranges::adjacent_find(sorted) != sorted.end())
    invalid("ids", "repeated lower level");
}

uint32_t checkedJsonId(const Json& value, size_t sourceCount, std::string_view context) {
  if (!value.is_number())
    invalid(context, "must be a nonnegative integer within its source table");
  // A valid glTF index fits in int, so converting to double before testing
  // integrality cannot round an out-of-range value into the valid domain.
  const double number = value.get<double>();
  if (!(number >= 0 && number <= INT_MAX && number < static_cast<double>(sourceCount)) ||
      number != std::trunc(number))
    invalid(context, "must be a nonnegative integer within its source table");
  return static_cast<uint32_t>(number);
}

bool nextCoverage(double authored, float previous, float& result) {
  if (!(authored >= 0 && authored <= 1)) return false;
  result = static_cast<float>(authored);
  return result < previous;
}

bool validJsonCoverage(const Json& coverage, size_t count) {
  if (!coverage.is_array() || coverage.size() != count) return false;
  float previous = 2.0f;
  for (const auto& value : coverage) {
    float next{};
    if (!value.is_number() || !nextCoverage(value.get<double>(), previous, next)) return false;
    previous = next;
  }
  return true;
}

void buildCoverage(AuthoredGltfLodChain& chain, const Value& extras) {
  if (extras.IsObject() && extras.Has(kCoverage)) {
    const auto& coverage = extras.Get(kCoverage);
    if (coverage.IsArray() && coverage.ArrayLen() == chain.levels.size()) {
      float previous = 2.0f;
      for (const auto& value : coverage.Get<Value::Array>()) {
        float next{};
        if (!value.IsNumber() || !nextCoverage(value.GetNumberAsDouble(), previous, next)) break;
        chain.minimumCoverage.push_back(next);
        previous = next;
      }
      if (chain.minimumCoverage.size() == chain.levels.size()) {
        chain.authoredCoverage = true;
        return;
      }
    }
  }

  chain.minimumCoverage.resize(chain.levels.size());
  const auto last = chain.levels.size() - 1;
  // Use a quarter-coverage progression for ordinary chains. Stretch the
  // exponent for unusually long chains to keep each threshold representable.
  const auto exponentScale = 2.0 / std::max(1.0, static_cast<double>(last) / 12.0);
  for (size_t level = 0; level < last; ++level)
    chain.minimumCoverage[level] = static_cast<float>(std::exp2(-exponentScale * static_cast<double>(level + 1)));
  chain.minimumCoverage[last] = 0.0f;
}

template<class Children>
void validateAcyclic(size_t count, const std::vector<AuthoredGltfLodChain>& chains,
                     const Children& visitChildren, std::string_view domain,
                     const std::stop_token& stop) {
  if (chains.empty()) return;
  std::vector<uint32_t> indegree(count);
  std::vector<const AuthoredGltfLodChain*> chainByRoot(count);
  for (const auto& chain : chains) chainByRoot[chain.root] = &chain;
  const auto outgoing = [&](uint32_t root, const auto& visit) {
    if (const auto* chain = chainByRoot[root])
      for (const auto child : std::span(chain->levels).subspan(1)) visit(child);
    visitChildren(root, visit);
  };
  size_t work = 0;
  for (uint32_t node = 0; node < count; ++node) {
    checkIteration(stop, work++);
    outgoing(node, [&](uint32_t child) {
      checkIteration(stop, work++);
      ++indegree[child];
    });
  }
  std::vector<uint32_t> roots;
  roots.reserve(count);
  for (uint32_t node = 0; node < count; ++node) {
    checkIteration(stop, work++);
    if (indegree[node] == 0) roots.push_back(node);
  }
  for (size_t cursor = 0; cursor < roots.size(); ++cursor) {
    checkIteration(stop, work++);
    outgoing(roots[cursor], [&](uint32_t child) {
      checkIteration(stop, work++);
      if (--indegree[child] == 0) roots.push_back(child);
    });
  }
  if (roots.size() != count) invalid(domain, "contains a level-of-detail cycle");
}

template<class Records>
std::vector<AuthoredGltfLodChain> readChains(
    const Records& rows, bool declared, size_t& remaining, std::string_view domain,
    const std::stop_token& stop) {
  if (rows.size() > INT_MAX) invalid(domain, "source table exceeds the index range");
  std::vector<AuthoredGltfLodChain> result;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    checkIteration(stop, i);
    const auto& row = rows[i];
    if (row.lods.empty() && !row.extensions.contains(kAuthoredGltfLodExtension)) continue;
    if (!declared) invalid(domain, "is missing from extensionsUsed");
    auto ids = ReadAuthoredGltfLodIds(row.extensions, row.lods, rows.size());
    if (ids.size() > remaining) invalid(domain, "exceeds the aggregate LOD reference limit");
    remaining -= ids.size();
    if (std::ranges::find(ids, i) != ids.end()) invalid(domain, "a level refers to itself");
    ids.insert(ids.begin(), i);
    AuthoredGltfLodChain chain{.root = i, .levels = std::move(ids)};
    buildCoverage(chain, row.extras);
    result.push_back(std::move(chain));
  }
  return result;
}

std::vector<AuthoredGltfLodChain> normalizeChains(
    Json& rows, bool declared, size_t& remaining, std::string_view domain,
    bool& rewritten, const std::stop_token& stop) {
  if (!rows.is_array() || rows.size() > INT_MAX) invalid(domain, "invalid source table");
  std::vector<AuthoredGltfLodChain> result;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    checkIteration(stop, i);
    auto& row = rows[i];
    const auto extensions = row.find("extensions");
    if (extensions == row.end()) continue;
    const auto extension = extensions->find(kAuthoredGltfLodExtension);
    if (extension == extensions->end()) continue;
    const auto context = std::string(domain) + "[" + std::to_string(i) + "]";
    if (!declared) invalid(context, "is missing from extensionsUsed");
    const auto ids = extension->find("ids");
    if (ids == extension->end() || !ids->is_array() || ids->empty() || ids->size() >= rows.size())
      invalid(context, "ids must be a nonempty array of lower level indices");
    if (ids->size() > remaining) invalid(context, "exceeds the aggregate LOD reference limit");
    remaining -= ids->size();
    AuthoredGltfLodChain chain{.root = i, .levels = {i}};
    chain.levels.reserve(ids->size() + 1);
    for (auto& id : *ids) {
      checkIteration(stop, chain.levels.size());
      const auto index = checkedJsonId(id, rows.size(), context);
      if (index == i) invalid(context, "a level refers to itself");
      if (id.is_number_float()) {
        id = static_cast<int>(index);
        rewritten = true;
      }
      chain.levels.push_back(index);
    }
    validateDistinct(std::span(chain.levels).subspan(1));
    if (const auto extras = row.find("extras"); extras != row.end() && extras->is_object()) {
      const auto coverage = extras->find(kCoverage);
      if (coverage != extras->end() && !validJsonCoverage(*coverage, chain.levels.size())) {
        // TinyGLTF drops null array entries and narrows integers. Discard the
        // unusable hint before that conversion can make it appear valid.
        extras->erase(coverage);
        rewritten = true;
      }
    }
    result.push_back(std::move(chain));
  }
  return result;
}

const AuthoredGltfLodChain* findChain(
    const std::vector<AuthoredGltfLodChain>& chains, uint32_t source) noexcept {
  const auto found = std::ranges::lower_bound(chains, source, {}, &AuthoredGltfLodChain::root);
  return found != chains.end() && found->root == source ? &*found : nullptr;
}

} // namespace

const AuthoredGltfLodChain* AuthoredGltfLodCatalog::nodeChain(uint32_t sourceNode) const noexcept {
  return findChain(nodes, sourceNode);
}

const AuthoredGltfLodChain* AuthoredGltfLodCatalog::materialChain(uint32_t sourceMaterial) const noexcept {
  return findChain(materials, sourceMaterial);
}

bool AuthoredGltfLodCatalog::isNodeTarget(uint32_t sourceNode) const noexcept {
  return sourceNode < nodeTargets.size() && nodeTargets[sourceNode] != 0;
}

std::vector<uint32_t> ReadAuthoredGltfLodIds(
    const tinygltf::ExtensionMap& extensions, std::span<const int> typed, size_t sourceCount) {
  const auto extension = extensions.find(kAuthoredGltfLodExtension);
  std::vector<uint32_t> result;
  const auto append = [&](int index) {
    if (index < 0 || static_cast<size_t>(index) >= sourceCount)
      invalid("ids", "lower level refers outside its source table");
    result.push_back(static_cast<uint32_t>(index));
  };
  if (extension == extensions.end()) {
    if (typed.size() > maxLodReferences || (!typed.empty() && typed.size() >= sourceCount))
      invalid("ids", "too many lower levels");
    result.reserve(typed.size());
    for (const auto id : typed) append(id);
  } else {
    const auto& body = extension->second;
    if (!body.IsObject() || !body.Has("ids") || !body.Get("ids").IsArray() ||
        body.Get("ids").ArrayLen() == 0 || body.Get("ids").ArrayLen() >= sourceCount ||
        body.Get("ids").ArrayLen() > maxLodReferences)
      invalid("ids", "must be a nonempty array of lower level indices");
    const auto& raw = body.Get("ids").Get<Value::Array>();
    result.reserve(raw.size());
    for (const auto& id : raw) {
      if (!id.IsInt()) invalid("ids", "lower level must be an integer source index");
      append(id.Get<int>());
    }
    if (!typed.empty() && (typed.size() != result.size() ||
        !std::ranges::equal(typed, result, [](int left, uint32_t right) {
          return left >= 0 && static_cast<uint32_t>(left) == right;
        })))
      invalid("ids", "raw and typed lower levels disagree");
  }
  validateDistinct(result);
  return result;
}

void SetAuthoredGltfLodIds(tinygltf::ExtensionMap& extensions, std::vector<int>& typed,
                           std::span<const uint32_t> ids) {
  if (ids.empty()) {
    extensions.erase(kAuthoredGltfLodExtension);
    typed.clear();
    return;
  }
  if (ids.size() > maxLodReferences) invalid("ids", "too many lower levels");
  validateDistinct(ids);
  Value::Object fields;
  if (const auto known = extensions.find(kAuthoredGltfLodExtension); known != extensions.end()) {
    if (!known->second.IsObject()) invalid("ids", "extension body must be an object");
    fields = known->second.Get<Value::Object>();
  }
  std::vector<int> nextTyped;
  Value::Array raw;
  nextTyped.reserve(ids.size());
  raw.reserve(ids.size());
  for (const auto index : ids) {
    if (index > INT_MAX) invalid("ids", "lower level cannot be represented by TinyGLTF");
    nextTyped.push_back(static_cast<int>(index));
    raw.emplace_back(static_cast<int>(index));
  }
  fields.insert_or_assign("ids", Value(std::move(raw)));
  extensions.insert_or_assign(kAuthoredGltfLodExtension, Value(std::move(fields)));
  typed.swap(nextTyped);
}

AuthoredGltfLodCatalog BuildAuthoredGltfLodCatalog(const tinygltf::Model& source,
                                                const std::stop_token& stop) {
  checkModelImportCancellation(stop);
  const bool declared = std::ranges::find(source.extensionsUsed, kAuthoredGltfLodExtension) != source.extensionsUsed.end();
  if (source.extensions.contains(kAuthoredGltfLodExtension))
    invalid("root", "can only appear on nodes and materials");
  size_t remaining = maxLodReferences;
  AuthoredGltfLodCatalog result;
  result.nodes = readChains(source.nodes, declared, remaining, "nodes", stop);
  result.materials = readChains(source.materials, declared, remaining, "materials", stop);
  validateAcyclic(source.nodes.size(), result.nodes, [&](uint32_t owner, const auto& visit) {
    for (const auto child : source.nodes[owner].children) {
      if (child < 0 || static_cast<size_t>(child) >= source.nodes.size())
        invalid("nodes", "hierarchy child refers outside the node table");
      visit(static_cast<uint32_t>(child));
    }
  }, "nodes", stop);
  validateAcyclic(source.materials.size(), result.materials, [](uint32_t, const auto&) {}, "materials", stop);
  if (!result.nodes.empty()) {
    result.nodeTargets.resize(source.nodes.size());
    for (const auto& chain : result.nodes)
      for (const auto target : std::span(chain.levels).subspan(1)) result.nodeTargets[target] = 1;
  }
  return result;
}

bool NormalizeGltfAuthoredLodJson(Json& document, const std::stop_token& stop) {
  checkModelImportCancellation(stop);
  const auto declarations = document.find("extensionsUsed");
  const bool declared = declarations != document.end() && declarations->is_array() &&
      std::ranges::any_of(*declarations, [](const auto& value) {
        return value.is_string() && value.template get_ref<const std::string&>() == kAuthoredGltfLodExtension;
      });
  if (const auto root = document.find("extensions"); root != document.end() && root->contains(kAuthoredGltfLodExtension))
    invalid("root", "can only appear on nodes and materials");
  bool rewritten = false;
  size_t remaining = maxLodReferences;
  if (const auto nodes = document.find("nodes"); nodes != document.end()) {
    const auto chains = normalizeChains(*nodes, declared, remaining, "nodes", rewritten, stop);
    validateAcyclic(nodes->size(), chains, [&](uint32_t owner, const auto& visit) {
      const auto& node = (*nodes)[owner];
      const auto children = node.find("children");
      if (children == node.end()) return;
      if (!children->is_array()) invalid("nodes", "children must be an array");
      for (const auto& child : *children) visit(checkedJsonId(child, nodes->size(), "nodes.children"));
    }, "nodes", stop);
  }
  if (const auto materials = document.find("materials"); materials != document.end()) {
    const auto chains = normalizeChains(*materials, declared, remaining, "materials", rewritten, stop);
    validateAcyclic(materials->size(), chains, [](uint32_t, const auto&) {}, "materials", stop);
  }
  return rewritten;
}

} // namespace container::geometry::gltf
