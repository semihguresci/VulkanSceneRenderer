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

[[nodiscard]] constexpr size_t gaussianSplatGpuBytesPerPoint(uint32_t coefficientCount) noexcept {
  return (12u + 3u * static_cast<size_t>(coefficientCount)) * sizeof(float);
}

struct GaussianSplat {
  glm::vec3 position{0.0f};
  glm::vec3 scale{0.0f};
  glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
  float opacity{0.0f};
};

enum class GaussianSplatColorSpace { Linear, Srgb };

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
};

struct GaussianSplatAsset {
  std::vector<GaussianSplatField> fields;
  // Detached scene node -> authored mesh. Retained independently from the
  // runtime triangle mesh slots because a source node can own only splats.
  std::vector<int> sourceNodeMeshes;

  [[nodiscard]] size_t splatCount() const;
  [[nodiscard]] uint32_t sphericalHarmonicCoefficientCount() const;
};

// Import into detached scene-local storage. Invalid or unsupported data throws.
[[nodiscard]] GaussianSplatAsset loadGaussianSplatPly(
    const std::filesystem::path& path, uintmax_t maxInputBytes, std::stop_token stop = {},
    const glm::dvec3& sourceOrigin = glm::dvec3(0.0),
    size_t maxGpuBytes = std::numeric_limits<size_t>::max());
[[nodiscard]] GaussianSplatAsset loadGaussianSplatGltf(
    const tinygltf::Model& model, std::stop_token stop = {},
    size_t maxGpuBytes = std::numeric_limits<size_t>::max());

} // namespace container::scene
