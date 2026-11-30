#pragma once

#include "Container/renderer/bim/BimModelCompare.h"
#include "Container/utility/ContentFingerprint.h"

#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace container::renderer {

struct BimRevisionSnapshot {
  std::filesystem::path path;
  util::ContentFingerprint fingerprint;
  std::vector<BimModelCompareElement> elements;
  // The common world uses the renderer axis convention and metres. For a known
  // projected CRS this maps it back to the active file's engineering metres.
  glm::dmat4 projectMetersFromCommonWorld{1.0};
  std::string coordinateReference;
  std::string diagnostic;
};

// Compare-ready immutable native IFC data. The digest must identify the exact
// expected STEP bytes. Render caches, IFCX fallbacks and runtime scale are excluded.
[[nodiscard]] BimRevisionSnapshot LoadBimRevisionSnapshot(
    const std::filesystem::path& path,
    const util::ContentFingerprint& expectedFingerprint,
    std::stop_token stop = {});

} // namespace container::renderer
