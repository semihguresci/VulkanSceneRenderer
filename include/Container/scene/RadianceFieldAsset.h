#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <stop_token>
#include <vector>

namespace container::scene {

inline constexpr size_t kMaxRadianceFieldPayloadBytes = 64 * 1024 * 1024;
inline constexpr uint32_t kMaxRadianceFieldGridEdge = 192;
inline constexpr uint32_t kMaxRadianceFieldShDegree = 2;
inline constexpr float kMaxRadianceFieldCoefficientMagnitude = 4096.f;
inline constexpr uint32_t kMaxRadianceFieldMarchSteps = 384;

struct RadianceFieldAsset {
  std::array<uint32_t, 3> dimensions{};
  uint32_t shDegree{};
  std::array<double, 3> trainingBoundsMin{}, trainingBoundsMax{};
  // Column-major similarity from training XYZ into the capture's raw source XYZ.
  std::array<double, 16> sourceFromTraining{};
  // X-fast grid vertices across the closed bounds. Each stores sigma, linear
  // RGB DC, and complete higher-order real spherical harmonics as RGB triples.
  std::vector<float> samples;
  util::ContentFingerprint sourceFingerprint;

  [[nodiscard]] uint32_t coefficientCount() const { return (shDegree + 1) * (shDegree + 1); }
  [[nodiscard]] uint32_t sampleStride() const { return 1 + 3 * coefficientCount(); }
};

struct RadianceFieldSample {
  double sigma{};
  std::array<double, 3> radiance{};
};

struct RadianceFieldIntegration {
  std::array<double, 3> premultipliedRadiance{};
  double opacity{};
};

// Read the v1 dense baked field and fingerprint the exact file bytes decoded.
// Invalid, incompatible or incomplete packages throw before publication.
[[nodiscard]] RadianceFieldAsset loadRadianceFieldAsset(const std::filesystem::path& path,
    std::stop_token stop = {});

// Positions, ray directions and distances are in training space. The direction
// follows the ray from camera into the field and is normalized internally.
[[nodiscard]] RadianceFieldSample sampleRadianceField(const RadianceFieldAsset& field,
    std::array<double, 3> position, std::array<double, 3> rayDirection);

// Reference clipped midpoint integrator with Beer–Lambert attenuation.
[[nodiscard]] RadianceFieldIntegration marchRadianceField(const RadianceFieldAsset& field,
    std::array<double, 3> origin, std::array<double, 3> rayDirection, uint32_t stepCount = 256,
    double maxDistance = std::numeric_limits<double>::infinity());

} // namespace container::scene
