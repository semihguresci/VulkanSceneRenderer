#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <stop_token>

namespace container::util {

inline constexpr size_t kMaxSiteGeologyFileBytes = 8 * 1024 * 1024;
inline constexpr size_t kMaxSiteGeologyBoreholes = 256;
inline constexpr size_t kMaxSiteGeologyIntervals = 32'768;
inline constexpr size_t kMaxSiteGeologySurfaces = 32;
inline constexpr size_t kMaxSiteGeologyVertices = 32'768;
inline constexpr size_t kMaxSiteGeologyTriangles = 65'536;

struct SiteGeologyProvenance {
  std::string reference;
  std::optional<double> scaleDenominator, verticalUncertaintyMetres;
};

struct SiteGeologyDiagnostic {
  std::string record, message;
};

struct SiteGeologyInterval {
  // One-based index within the hole's original log, before invalid rows are omitted.
  size_t sourceRow{};
  double fromDepthMetres{}, toDepthMetres{};
  std::string lithology;
};

struct SiteGeologyBorehole {
  std::string id;
  SitePoint collarMetres{};
  bool vertical{};
  std::optional<double> totalDepthMetres;
  // Declared total depth, or the greatest well-formed logged depth. Valid
  // endpoints still establish reported extent when a row's lithology is unusable.
  double loggedDepthMetres{};
  SiteGeologyProvenance source;
  // Sorted by measured depth. Rows involved in overlaps are excluded.
  std::vector<SiteGeologyInterval> intervals;
};

struct SiteGeologySurface {
  std::string id, name;
  SiteGeologyProvenance source;
  std::vector<SitePoint> verticesMetres;
  std::vector<std::array<uint32_t, 3>> triangles;
};

struct SiteGeologyData {
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  std::string horizontalReference, verticalReference;
  double horizontalMetresPerUnit{1}, elevationMetresPerUnit{1}, depthMetresPerUnit{1};
  // Coordinates and depths are converted to metres. Elevations are still in
  // the source datum until the dataset is aligned with the active site frame.
  std::vector<SiteGeologyBorehole> boreholes;
  std::vector<SiteGeologySurface> surfaces;
  std::vector<SiteGeologyDiagnostic> diagnostics;
};

[[nodiscard]] SiteGeologyData LoadSiteGeologyData(const std::filesystem::path&, std::stop_token = {});

} // namespace container::util
