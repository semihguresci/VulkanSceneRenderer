#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace container::renderer {

using LightReceiverCollectionId = uint32_t;
inline constexpr LightReceiverCollectionId kAllLightReceivers = 0;

enum class LightReceiverKind {
  SourceNode,
  RuntimeNode,
  BimElement,
};

struct LightReceiverMember {
  LightReceiverKind kind{LightReceiverKind::SourceNode};
  uint32_t nodeIndex{};
  // The BIM document's resolved UTF-8 path scopes GUID and source IDs.
  std::string bimDocument;
  std::string bimElement;

  bool operator==(const LightReceiverMember&) const = default;
};

struct LightReceiverCollection {
  LightReceiverCollectionId id{};
  std::string name;
  std::vector<LightReceiverMember> members;

  bool operator==(const LightReceiverCollection&) const = default;
};

struct ResolvedLightReceiverCollection {
  LightReceiverCollectionId id{};
  std::vector<uint32_t> receiverKeys;
};

// Matches the receiver lookup in lighting_structs.slang: collection count, sorted triples of
// (id, receiver word offset, receiver count), then sorted receiver keys.
// An empty collection still has a table entry and receives no linked light.
[[nodiscard]] std::vector<uint32_t> packLightReceiverLinks(
    std::vector<ResolvedLightReceiverCollection> collections);

} // namespace container::renderer
