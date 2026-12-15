#pragma once

#include "Container/utility/BimCoordination.h"
#include "Container/utility/BimTakeoff.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/SiteReferenceFrame.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace container::util {

inline constexpr std::size_t kMaxIfcFederationSources = 16;

// In column-major order. The rigid transform maps canonical Y-up source metres
// to project metres, after IFC axis conversion and source-unit calibration.
using IfcFederationMatrix = std::array<double, 16>;

enum class IfcFederationUnitEvidence { Unknown, Ifc, Manual };
enum class IfcFederationCoordinateEvidence { Unknown, SharedEngineering, IfcMapConversion, Manual };

struct IfcFederationSource {
  std::string key;
  std::string name;
  // Load resolves relative references against the workspace file's directory.
  // Save interprets relative paths against the destination directory.
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  bool visible{true};
  std::optional<double> metresPerSourceUnit;
  IfcFederationUnitEvidence unitEvidence{IfcFederationUnitEvidence::Unknown};
  IfcFederationCoordinateEvidence coordinateEvidence{IfcFederationCoordinateEvidence::Unknown};
  std::string coordinateReference;
  std::optional<IfcFederationMatrix> projectFromSourceMeters;
  std::string evidenceNote;
  std::string horizontalReference;
  std::string verticalReference;
  std::optional<double> mapMetresPerUnit;
  bool operator==(const IfcFederationSource&) const = default;
};

struct IfcFederationSelection {
  std::string sourceKey;
  // The captured revision can be stale. Resolution must verify this fingerprint.
  ContentFingerprint fingerprint;
  std::string ifcGuid;
  std::string ifcSourceId;
  bool operator==(const IfcFederationSelection&) const = default;
};

struct IfcFederationCaptureView {
  std::string layerKey;
  std::string cameraId;
  bool operator==(const IfcFederationCaptureView&) const = default;
};

struct IfcFederationWorkspace {
  std::string key;
  std::vector<IfcFederationSource> sources;
  std::optional<IfcFederationSelection> selection;
  std::optional<SiteWorkspace> site;
  std::optional<IfcFederationCaptureView> captureView;
  std::optional<BimTakeoffRecord> takeoff;
  std::vector<BimCoordinationCheck> coordinationChecks;
  bool operator==(const IfcFederationWorkspace&) const = default;
};

enum class IfcFederationSourceStatus { Identical, Missing, Changed, Unreadable };

struct IfcFederationSourceInspection {
  IfcFederationSourceStatus status{IfcFederationSourceStatus::Unreadable};
  std::filesystem::path path;
  std::optional<ContentFingerprint> fingerprint;
  std::string message;
};

[[nodiscard]] bool IsRigidIfcFederationPlacement(const IfcFederationMatrix& matrix);
void ValidateIfcFederationWorkspace(const IfcFederationWorkspace& workspace);
[[nodiscard]] IfcFederationWorkspace LoadIfcFederationWorkspace(const std::filesystem::path& path);
void SaveIfcFederationWorkspace(const std::filesystem::path& path,
                                const IfcFederationWorkspace& workspace);

// Examine the stored source or a proposed replacement without changing either.
[[nodiscard]] IfcFederationSourceInspection InspectIfcFederationSource(
    const IfcFederationSource& source, const std::filesystem::path& proposedPath = {},
    std::stop_token stop = {});

} // namespace container::util
