#pragma once

#include "Container/robotics/SensorCamera.h"
#include "Container/utility/ContentFingerprint.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace container::robotics {

inline constexpr size_t kCameraPlacementMaxCandidates = 32;
inline constexpr size_t kCameraPlacementMaxTargets = 512;
inline constexpr size_t kCameraPlacementMaxTargetTriangles = 500'000;

struct CameraPlacementCandidate {
  std::string name;
  SensorCameraSettings settings;
  SensorCameraFrame frame;
  bool includedInLayout{true};
};

struct CameraPlacementTerrainLayerRef {
  std::string key;
  // Fingerprint of the registered raster crop, including its input metadata.
  util::ContentFingerprint fingerprint;
  bool operator==(const CameraPlacementTerrainLayerRef&) const = default;
};

struct CameraPlacementOutdoor {
  std::filesystem::path workspacePath;
  util::ContentFingerprint workspaceFingerprint;
  CameraPlacementTerrainLayerRef ground;
  std::optional<CameraPlacementTerrainLayerRef> surface;
  // Acquisition date as YYYY, YYYY-MM or YYYY-MM-DD. A retained surface
  // keeps this date when comparing ground-only coverage.
  std::string surfaceDate;
  bool includeSurface{};
  uint32_t cameraBudget{1};
  bool operator==(const CameraPlacementOutdoor&) const = default;
};

struct CameraPlacementTargetRequirement {
  uint32_t instanceId{};
  double weight{1.0};
  double minimumPixelsPerMetre{};
  uint32_t requiredViews{1};
  double requiredFraction{1.0};
  bool operator==(const CameraPlacementTargetRequirement&) const = default;
};

struct CameraPlacementBimLayout {
  std::filesystem::path sourcePath;
  util::ContentFingerprint sourceFingerprint;
  uint32_t cameraBudget{1};
  // Normalized by instance ID on load.
  std::vector<CameraPlacementTargetRequirement> targets;
  bool operator==(const CameraPlacementBimLayout&) const = default;
};

struct CameraPlacementRecipe {
  // Version 1 uses a glTF label map. Version 2 uses an IFC terrain workspace.
  // Version 3 stores a weighted BIM layout with an optional terrain scenario.
  // Paths returned by load are absolute.
  std::filesystem::path labelPath;
  std::string labelSha256;
  std::vector<CameraPlacementCandidate> candidates;
  // Normalized into ascending order by the loader.
  std::vector<uint32_t> targetInstanceIds;
  std::optional<CameraPlacementOutdoor> outdoor;
  std::optional<CameraPlacementBimLayout> bimLayout;
};

[[nodiscard]] bool isCameraPlacementSurfaceDate(std::string_view value) noexcept;
[[nodiscard]] bool isCameraPlacementTargetRequirementValid(const CameraPlacementTargetRequirement& value) noexcept;
[[nodiscard]] CameraPlacementRecipe loadCameraPlacementRecipe(const std::filesystem::path& path);
void writeCameraPlacementRecipe(const std::filesystem::path& path, const CameraPlacementRecipe& recipe);
void writeCameraPlacementSensorSpec(const std::filesystem::path& path, const CameraPlacementCandidate& candidate);

// Preserve the calibrated image rays when rendering into a different raster.
[[nodiscard]] SensorCameraSettings fitCameraPlacementCalibration(const SensorCameraSettings& settings,
                                                                  uint32_t width, uint32_t height);

enum class CameraTargetVisibility { Visible, Occluded, OutOfFrame, OutsideRange, Ambiguous, Unknown };

enum class CameraCoverageObstructionKind { Model, Ground, Surface };

struct CameraCoverageObstruction {
  CameraCoverageObstructionKind kind;
  glm::dvec3 worldMetres;
};

struct CameraPlacementTerrainRay {
  // A measured intersection can prove occlusion even if another segment of
  // the ray crosses an area without elevation samples.
  std::optional<CameraCoverageObstruction> obstruction;
  bool missingElevation{};
};

// Sensor-world endpoints and witnesses are in REP-103 metres.
using CameraPlacementTerrainQuery = std::function<CameraPlacementTerrainRay(glm::dvec3 from, glm::dvec3 to)>;

struct CameraTargetVisibilityResult {
  CameraTargetVisibility state{CameraTargetVisibility::Ambiguous};
  uint64_t visiblePixels{};
  uint64_t projectedSamples{};
  uint64_t closerDepthSamples{};
  uint64_t unresolvedSamples{};
  bool analysisLimited{};
  uint64_t renderedVisiblePixels{};
  uint64_t missingElevationSamples{};
  std::optional<CameraCoverageObstruction> obstruction;
};

// visiblePixels is an exact label histogram count. For a zero count, test
// the target's REP-103 metre triangles against the same top-left camera raster.
// The occlusion evidence bounds the nearest target depth at each possible pixel
// centre, allowing 1/16 px of raster quantization. It needs at least four
// samples, all with strictly closer, positive scene depth. Separation must
// exceed 0.1 mm or 20 ppm of target depth, whichever is greater.
// An empty axialDepth span still allows geometric frame and range rejection.
[[nodiscard]] CameraTargetVisibilityResult analyzeCameraTargetVisibility(
    const CameraPlacementCandidate& candidate,
    std::span<const std::array<glm::dvec3, 3>> triangles,
    std::span<const float> axialDepth, uint64_t visiblePixels);

// Render the model scene without the selectable ground and surface rasters.
// Then query the requested terrain scenario between the camera and each
// inferred target sample. `visiblePixels` counts model ID pixels confirmed
// by clear terrain, while `renderedVisiblePixels` retains the input ID count.
[[nodiscard]] CameraTargetVisibilityResult analyzeOutdoorCameraTargetVisibility(
    const CameraPlacementCandidate& candidate,
    std::span<const std::array<glm::dvec3, 3>> triangles,
    std::span<const float> axialDepth, std::span<const uint32_t> instanceIds,
    uint32_t targetInstanceId, const CameraPlacementTerrainQuery& terrainQuery);

struct CameraPlacementCoverageTarget {
  uint32_t instanceId{};
  double weight{1.0};
};

struct CameraPlacementLayoutStep {
  size_t candidateIndex{};
  double gain{};
  std::vector<uint32_t> newlyCoveredTargetIds;
};

struct CameraPlacementLayout {
  std::vector<CameraPlacementLayoutStep> steps;
  std::vector<uint32_t> uncoveredTargetIds;
  double coveredWeight{};
};

// Evidence is row-major by candidate and requested target. Select the
// greatest newly covered weight at each step, breaking ties by input order.
// A target contributes its weight once, using only confirmed visible results.
[[nodiscard]] CameraPlacementLayout selectCameraPlacementLayout(
    std::span<const CameraPlacementCoverageTarget> targets,
    std::span<const CameraTargetVisibilityResult> evidence, size_t candidateCount, size_t cameraBudget);

} // namespace container::robotics
