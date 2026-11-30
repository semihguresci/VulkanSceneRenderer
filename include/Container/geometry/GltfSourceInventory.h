#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <filesystem>
#include <vector>

namespace container::geometry {

struct GltfSourceDependency {
  // Path relative to the primary source's directory. Includes any required
  // relative traversal, so the original package layout can be relocated.
  std::filesystem::path relativePath;
  util::ContentFingerprint fingerprint;
  bool operator==(const GltfSourceDependency&) const = default;
};

struct GltfSourceInventory {
  util::ContentFingerprint primary;
  std::vector<GltfSourceDependency> dependencies;
  bool operator==(const GltfSourceInventory&) const = default;
};

} // namespace container::geometry
