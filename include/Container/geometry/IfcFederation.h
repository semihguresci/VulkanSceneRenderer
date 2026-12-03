#pragma once

#include "Container/geometry/DotBimLoader.h"
#include "Container/geometry/IfcFederationIdentity.h"
#include "Container/utility/ContentFingerprint.h"

#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace container::geometry::ifc {

// One native IFC file, retained independently of the published model. The
// engineering frame uses the renderer axes. commonFromProjectMetres applies an
// authored map conversion when coordinateReference is nonempty. Automatic
// federation uses the separate, validated horizontal and vertical evidence.
struct IfcFederationSource {
  std::filesystem::path path;
  util::ContentFingerprint fingerprint;
  dotbim::Model model;
  glm::dmat4 commonFromProjectMetres{1.0};
  std::string coordinateReference;
  std::string diagnostic;
  bool authoredPlacementsComplete{true};
  std::string horizontalReference;
  std::string verticalReference;
  std::optional<double> mapMetresPerUnit;
};

struct IfcFederationInput {
  std::string key;
  const IfcFederationSource* source{};
  bool visible{true};
  // Exact stored or explicit rigid alignment in +Y-up metres. The first source
  // otherwise defines the local frame. Later sources require a shared CRS.
  std::optional<glm::dmat4> federationFromProjectMetres;
  std::optional<double> declaredMetresPerSourceUnit;
};

struct IfcFederationSourceReceipt {
  std::string key;
  std::filesystem::path path;
  util::ContentFingerprint fingerprint;
  bool visible{true};
  std::optional<glm::dmat4> federationFromProjectMetres;
  std::optional<double> metresPerSourceUnit;
  std::optional<double> metresPerImportedUnit;
  std::string coordinateReference;
  std::string diagnostic;
  size_t productCount{};
  size_t meshCount{};
  std::string horizontalReference;
  std::string verticalReference;
  std::optional<double> mapMetresPerUnit;
};

struct IfcFederationResult {
  dotbim::Model model;
  std::vector<IfcFederationSourceReceipt> sources;
};

[[nodiscard]] std::string QualifyIfcFederationSourceId(std::string_view key, std::string_view raw);

[[nodiscard]] IfcFederationSource LoadIfcFederationSource(
    const std::filesystem::path& path,
    std::optional<util::ContentFingerprint> expected = {},
    std::stop_token stop = {});

// Compose only retained CPU sources. A missing, hidden, or unplaced source
// retains a receipt. Publication and previous-scene retention are caller-owned.
[[nodiscard]] IfcFederationResult ComposeIfcFederation(
    std::span<const IfcFederationInput> sources, std::stop_token stop = {});

struct AuthoredBimInput {
  std::string key;
  const dotbim::Model* asset{};
  glm::dmat4 rendererFromImported{1.0};
};

// Project placement is explicit in renderer units. Native site federation
// retains its separate metre, CRS and rigid alignment requirements.
[[nodiscard]] dotbim::Model ComposeAuthoredBim(
    const dotbim::Model* base, std::span<const AuthoredBimInput> instances,
    std::stop_token stop = {});

} // namespace container::geometry::ifc
