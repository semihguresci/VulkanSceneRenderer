#pragma once

#include "Container/renderer/lighting/LightLinking.h"

#include <tiny_gltf.h>

#include <filesystem>
#include <span>

namespace container::renderer {

// Source node memberships refer to the supplied model's node table. The BIM
// document path in each returned member is an absolute normalized UTF-8 path.
[[nodiscard]] std::vector<LightReceiverCollection> readGltfLightReceiverCollections(
    const tinygltf::Model& model, const std::filesystem::path& sourcePath);
[[nodiscard]] LightReceiverCollectionId readGltfEmitterReceiverCollection(
    const tinygltf::Node& node);
[[nodiscard]] bool hasGltfLightReceiverMetadata(const tinygltf::Model& model);

// Portable export keeps runtime node indices until explicit graph compaction.
// The map supplies the source node behind those runtime export indices.
void writeGltfLightReceiverCollections(
    tinygltf::Model& model, std::span<const LightReceiverCollection> collections,
    std::span<const int32_t> runtimeToSource, const std::filesystem::path& destination);
void setGltfEmitterReceiverCollection(tinygltf::Node& node, LightReceiverCollectionId id);

} // namespace container::renderer
