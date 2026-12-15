#pragma once

#include "Container/scene/GaussianSplatAsset.h"

namespace container::scene {

// Decode native SPZ versions 2–4 with the default right/up/back axes.
// Throws on an unsupported encoding, malformed data or exhausted import budget.
[[nodiscard]] GaussianSplatAsset loadGaussianSplatSpz(
    const std::filesystem::path& path, uintmax_t maxInputBytes, std::stop_token stop = {},
    const glm::dvec3& sourceOrigin = glm::dvec3(0.0),
    size_t maxGpuBytes = std::numeric_limits<size_t>::max(),
    size_t maxDecodedBytes = kDefaultGaussianDecodedBytes);

} // namespace container::scene
