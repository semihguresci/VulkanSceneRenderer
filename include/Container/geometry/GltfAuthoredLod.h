#pragma once

#include <nlohmann/json_fwd.hpp>
#include <tiny_gltf.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <vector>

namespace container::geometry::gltf {

inline constexpr char kAuthoredGltfLodExtension[] = "MSFT_lod";

struct AuthoredGltfLodChain {
  uint32_t root{};
  // Source IDs in authored order, including the highest-detail root at 0.
  std::vector<uint32_t> levels;
  std::vector<float> minimumCoverage;
  bool authoredCoverage{};
};

struct AuthoredGltfLodCatalog {
  // Both collections are sorted by their source root index.
  std::vector<AuthoredGltfLodChain> nodes;
  std::vector<AuthoredGltfLodChain> materials;
  std::vector<uint8_t> nodeTargets;

  [[nodiscard]] const AuthoredGltfLodChain* nodeChain(uint32_t sourceNode) const noexcept;
  [[nodiscard]] const AuthoredGltfLodChain* materialChain(uint32_t sourceMaterial) const noexcept;
  [[nodiscard]] bool isNodeTarget(uint32_t sourceNode) const noexcept;
};

[[nodiscard]] AuthoredGltfLodCatalog BuildAuthoredGltfLodCatalog(
    const tinygltf::Model&, const std::stop_token& stop = {});

// Validate before TinyGLTF can narrow IDs or discard malformed JSON members.
// Integral decimals are normalized to the integer representation.
[[nodiscard]] bool NormalizeGltfAuthoredLodJson(nlohmann::json&, const std::stop_token& stop = {});

// Read and write equivalent raw and TinyGLTF typed IDs. An empty typed field
// is allowed for a raw-only in-memory model. Any conflicting populated fields
// are rejected. Writing preserves other extension fields.
[[nodiscard]] std::vector<uint32_t> ReadAuthoredGltfLodIds(
    const tinygltf::ExtensionMap&, std::span<const int> typed, size_t sourceCount);
void SetAuthoredGltfLodIds(tinygltf::ExtensionMap&, std::vector<int>& typed,
                           std::span<const uint32_t> ids);

} // namespace container::geometry::gltf
