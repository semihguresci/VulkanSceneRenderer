#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <stop_token>

namespace container::util {

inline constexpr uint64_t kMaxGaussianTileInputBytes = 16ull * 1024 * 1024;
inline constexpr uint64_t kMaxGaussianTileGpuBytes = 16ull * 1024 * 1024;

struct GaussianTile {
  std::string id;
  // Origin in canonical capture metres. Bounds are offsets in this tile's Y-up frame.
  SitePoint origin{}, boundsMin{}, boundsMax{};
  double geometricError{};
  std::vector<uint32_t> children{};
  // Source file relative to the manifest. Check it when requesting the tile.
  std::filesystem::path path{};
  ContentFingerprint fingerprint{};
  uint64_t gpuBytes{};
};

struct GaussianTileManifest {
  std::filesystem::path directory;
  ContentFingerprint sourceFingerprint;
  SiteNeuralCaptureProvenance provenance;
  uint32_t root{};
  std::vector<GaussianTile> tiles{};
};

// Parses only the manifest. A missing tile does not prevent the rest of the site from opening.
[[nodiscard]] GaussianTileManifest LoadGaussianTileManifest(
    const std::filesystem::path& path, std::stop_token stop = {});

// Resolves within the manifest directory and verifies the requested tile's exact bytes.
[[nodiscard]] std::filesystem::path ResolveGaussianTileSource(
    const GaussianTileManifest& manifest, const GaussianTile& tile, std::stop_token stop = {});

} // namespace container::util
