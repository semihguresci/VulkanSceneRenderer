#pragma once

#include "Container/scene/SceneProvider.h"

#include <glm/gtc/quaternion.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <stop_token>
#include <string_view>
#include <vector>

namespace tinygltf {
class Model;
}

namespace container::scene {

inline constexpr std::string_view kGaussianSplatGltfExtension = "KHR_gaussian_splatting";

inline constexpr uint32_t kGaussianSplatMaterialFloatCount = 8;
// Keep detached CPU and untrusted imports bounded. Local renderer loads can
// supply a larger limit independently of encoded file and GPU payload limits.
inline constexpr size_t kDefaultGaussianDecodedBytes = 512u * 1024u * 1024u;

[[nodiscard]] constexpr size_t gaussianSplatGpuBytesPerPoint(uint32_t coefficientCount,
                                                            bool relightable = false) noexcept {
  return (12u + 3u * static_cast<size_t>(coefficientCount) +
          (relightable ? kGaussianSplatMaterialFloatCount : 0u)) * sizeof(float);
}

struct GaussianSplat {
  glm::vec3 position{0.0f};
  glm::vec3 scale{0.0f};
  glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
  float opacity{0.0f};
};

enum class GaussianSplatColorSpace { Linear, Srgb };

struct GaussianSplatMaterial {
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
  float roughness{1.0f};
  glm::vec3 albedo{0.0f};
  float metallic{0.0f};
};

struct GaussianSplatField {
  size_t sourceMesh{0};
  size_t sourcePrimitive{0};
  GaussianSplatColorSpace colorSpace{GaussianSplatColorSpace::Srgb};
  uint32_t coefficientCount{0};
  std::vector<GaussianSplat> splats;
  // Coefficients are stored per splat, by degree then by increasing order.
  // Reconstruct and blend RGB in the field's authored color space.
  std::vector<glm::vec3> coefficients;
  SceneProviderBounds bounds;
  // Empty for baked illumination. Marked PLY fields carry one material per splat.
  std::vector<GaussianSplatMaterial> materials;
};

struct GaussianSplatAsset {
  std::vector<GaussianSplatField> fields;
  // Detached scene node -> authored mesh. Retained independently from the
  // runtime triangle mesh slots because a source node can own only splats.
  std::vector<int> sourceNodeMeshes;

  [[nodiscard]] size_t splatCount() const;
  [[nodiscard]] uint32_t sphericalHarmonicCoefficientCount() const;
  [[nodiscard]] bool hasRelightableMaterials() const;
};

// Import into detached scene-local storage. Invalid or unsupported data throws.
[[nodiscard]] GaussianSplatAsset loadGaussianSplatPly(
    const std::filesystem::path& path, uintmax_t maxInputBytes, std::stop_token stop = {},
    const glm::dvec3& sourceOrigin = glm::dvec3(0.0),
    size_t maxGpuBytes = std::numeric_limits<size_t>::max(),
    size_t maxDecodedBytes = kDefaultGaussianDecodedBytes);
[[nodiscard]] GaussianSplatAsset loadGaussianSplatGltf(
    const tinygltf::Model& model, std::stop_token stop = {},
    size_t maxGpuBytes = std::numeric_limits<size_t>::max(),
    size_t maxDecodedBytes = kDefaultGaussianDecodedBytes);

} // namespace container::scene
