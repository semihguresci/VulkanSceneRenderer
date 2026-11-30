#pragma once

#include "Container/geometry/GltfSourceInventory.h"

#include <compare>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace container::robotics {

struct GltfSensorLabelIdentity {
  // Indices in the authored glTF node table and EXT_mesh_gpu_instancing
  // accessors. An ordinary node has no instance index.
  uint32_t nodeIndex{};
  std::optional<uint32_t> instanceIndex;
  auto operator<=>(const GltfSensorLabelIdentity&) const = default;
};

struct GltfSensorClass {
  uint32_t semanticId{};
  std::string name;
  bool operator==(const GltfSensorClass&) const = default;
};

struct GltfSensorInstance {
  GltfSensorLabelIdentity source;
  uint32_t instanceId{};
  uint32_t semanticId{};
  bool operator==(const GltfSensorInstance&) const = default;
};

struct GltfSensorLabelMap {
  geometry::GltfSourceInventory source;
  double metersPerSourceUnit{};
  uint32_t sceneIndex{};
  std::vector<GltfSensorClass> classes;
  // Sorted by authored identity in maps returned by the readers.
  std::vector<GltfSensorInstance> instances;
  bool operator==(const GltfSensorLabelMap&) const = default;
};

[[nodiscard]] GltfSensorLabelMap parseGltfSensorLabels(std::string_view json);
[[nodiscard]] GltfSensorLabelMap readGltfSensorLabels(const std::filesystem::path& path);
[[nodiscard]] nlohmann::json gltfSensorLabelSourceJson(const GltfSensorLabelMap& labels);
[[nodiscard]] std::string serializeGltfSensorLabelManifest(const GltfSensorLabelMap& labels);

// Verifies the exact imported bytes and the active scene and unit settings.
// Paths in the sidecar are comparison keys, and this function never opens them.
void validateGltfSensorLabelsSource(const GltfSensorLabelMap& labels,
    const geometry::GltfSourceInventory& inventory, double metersPerSourceUnit, uint32_t sceneIndex);

// Use with a map returned by parseGltfSensorLabels or readGltfSensorLabels.
[[nodiscard]] const GltfSensorInstance* findGltfSensorInstance(
    const GltfSensorLabelMap& labels, GltfSensorLabelIdentity identity) noexcept;

} // namespace container::robotics
