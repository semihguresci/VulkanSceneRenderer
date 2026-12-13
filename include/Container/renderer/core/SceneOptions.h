#pragma once

#include <Container/utility/TextureMemoryBudget.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace container::renderer {

// Sentinel used by SceneManager to build the local diagnostic scene from
// multiple generated/sample assets instead of loading a single glTF file.
inline constexpr std::string_view kDefaultSceneModelToken = "__default_test_scene__";
inline constexpr std::array<std::string_view, 3> kDefaultSceneModelRelativePaths = {{
    "models/glTF-Sample-Models/2.0/Triangle/glTF/Triangle.gltf",
    "models/glTF-Sample-Models/2.0/Cube/glTF/Cube.gltf",
    "__procedural_uv_sphere__",
}};

struct AllocationOptions {
  std::uint64_t assetMemoryBytes{};
  std::uint64_t assetUploadBytes{};
};

struct SceneOptions {
  std::string modelPath;
  float importScale{1.0f};
  int gltfSceneIndex{-1};
  std::uint32_t maxSceneObjects{4096};
  std::uint32_t textureMemoryMiB{material::kDefaultGltfTextureMemoryMiB};
  std::uint32_t textureStreamingFallbackExtent{};
  bool experimentalGltfLinkedAssets{};
  bool experimentalGltfMaterials{};
  bool experimentalOpacityMicromaps{};
};

} // namespace container::renderer
