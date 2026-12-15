#pragma once

#include "Container/utility/BimConstructionSchedule.h"
#include "Container/utility/BimCoordination.h"
#include "Container/utility/BimTakeoff.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/InspectionCharacteristics.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace container::util {

enum class ReviewProjectSourceKind { PrimaryGltf, BimModel };

struct ReviewProjectDependency {
  // A relative dependency path is resolved against the source file's directory.
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  bool operator==(const ReviewProjectDependency &) const = default;
};

struct ReviewProjectSource {
  std::string key;
  ReviewProjectSourceKind kind{ReviewProjectSourceKind::PrimaryGltf};
  // Load returns a resolved path. On save, a relative path is relative to the project folder.
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  double importScale{1.0};
  std::optional<double> metresPerSourceUnit;
  std::array<double, 3> placementTranslation{};
  // Optional active source scene and column-major root transform for glTF.
  std::optional<uint32_t> gltfScene;
  std::optional<std::array<double, 16>> placementMatrix;
  std::vector<ReviewProjectDependency> dependencies;
};

struct ReviewProjectSelection {
  std::string sourceKey;
  // Snapshot of ReviewProjectSourceRevision at the time of selection.
  ContentFingerprint fingerprint;
  std::string ifcGuid;
  std::string ifcSourceId;
  std::optional<uint32_t> gltfSourceNode;
  std::optional<uint32_t> gltfPrimitive;
  std::optional<uint32_t> gltfInstance;
  std::optional<uint32_t> gltfScene;
  bool operator==(const ReviewProjectSelection &) const = default;
};

inline constexpr size_t kMaxReviewExplosionViews = 128;
inline constexpr size_t kMaxReviewExplosionRulesPerView = 4096;
inline constexpr size_t kMaxReviewExplosionRules = 16384;
inline constexpr size_t kMaxReviewExplosionViewNameBytes = 512;

struct ReviewExplosionRule {
  ReviewProjectSelection occurrence;
  // Renderer world axes. Applying a view normalizes the direction before
  // multiplying by the distance in renderer units and the view amount.
  std::array<double, 3> direction{1.0, 0.0, 0.0};
  double distance{1.0};
  bool operator==(const ReviewExplosionRule &) const = default;
};

struct ReviewExplosionView {
  std::string name;
  double amount{};
  std::vector<ReviewExplosionRule> rules;
  bool operator==(const ReviewExplosionView &) const = default;
};

inline constexpr size_t kMaxReviewAssemblyPartsScopes = 128;
inline constexpr size_t kMaxReviewAssemblyPartMappings = 16384;
inline constexpr size_t kMaxReviewAssemblyItemNumbers = 65536;
inline constexpr size_t kMaxReviewAssemblyPartIdBytes = 512;
inline constexpr size_t kMaxReviewAssemblyItemKeyBytes = 1024;

struct ReviewAssemblyPartMapping {
  uint32_t mesh{};
  std::string partId;
  bool operator==(const ReviewAssemblyPartMapping &) const = default;
};

struct ReviewAssemblyItemNumber {
  std::string key;
  uint32_t itemNumber{};
  bool operator==(const ReviewAssemblyItemNumber &) const = default;
};

struct ReviewAssemblyParts {
  std::string sourceKey;
  // Snapshot of the source revision that owns these mesh ordinals and item keys.
  ContentFingerprint revision;
  uint32_t scene{};
  bool calloutsVisible{};
  std::vector<ReviewAssemblyPartMapping> mappings;
  std::vector<ReviewAssemblyItemNumber> itemNumbers;
  bool operator==(const ReviewAssemblyParts &) const = default;
};

enum class ReviewMeasurementKind {
  TwoPoint, Chained, PointAngle, EdgeAngle, FaceAngle, PlanarArea, SurfaceArea, SolidVolume, RegionArea, RegionVolume,
  Circle, Thickness
};

enum class ReviewMeasurementStatus { Verified, Unverified, SourceChanged, Unresolved, Ambiguous };
enum class ReviewMeasurementDisplayUnit { Meters, Centimeters, Millimeters, Degrees, Radians };
enum class ReviewMeasurementCanonicalUnit {
  Meters, RendererUnits, Radians, SquareMeters, SquareRendererUnits, CubicMeters, CubicRendererUnits
};
enum class ReviewMeasurementCalibrationStatus { Known, Declared, Unknown, Incompatible };
enum class ReviewMeasurementSnapKind { HitPoint, Vertex, Edge, EdgeMidpoint, FaceInterior, BoundsCorner, BoundsCenter };
enum class ReviewMeasurementPlane { AsDrawn, XY, XZ, YZ };
enum class ReviewMeasurementCircleMode { RimPoints, ClosedBoundary };
enum class ReviewMeasurementThicknessMode { InwardNormal, ExplicitWorld };

using ReviewMeasurementPoint = std::array<double, 3>;
inline constexpr size_t kMaxReviewMeasurementPlanarVertices = 4096;
inline constexpr size_t kMaxReviewMeasurementMeshFaces = 16384;
inline constexpr size_t kMaxReviewMeasurementCircleSamples = 4096;

struct ReviewMeasurementRegionBox {
  ReviewMeasurementPoint center{};
  ReviewMeasurementPoint rotationDegrees{};
  // Full dimensions in renderer units, along the box's local axes.
  ReviewMeasurementPoint dimensions{1.0, 1.0, 1.0};
  bool operator==(const ReviewMeasurementRegionBox &) const = default;
};

struct ReviewMeasurementCircle {
  ReviewMeasurementCircleMode mode{ReviewMeasurementCircleMode::RimPoints};
  // Lengths and center use renderer world units. The axis is a unit normal.
  // The measurement's canonical value is the diameter with calibration applied.
  ReviewMeasurementPoint center{};
  ReviewMeasurementPoint axis{};
  double radius{};
  double radialRms{};
  double radialMaximum{};
  double planarityMaximum{};
  double radialTolerance{};
  double planarityTolerance{};
  double coverageDegrees{};
  uint32_t sampleCount{};
  bool operator==(const ReviewMeasurementCircle &) const = default;
};

struct ReviewMeasurementThickness {
  ReviewMeasurementThicknessMode mode{ReviewMeasurementThicknessMode::InwardNormal};
  // Last verified unit vector pointing from entry to exit in renderer world coordinates.
  ReviewMeasurementPoint direction{};
  bool operator==(const ReviewMeasurementThickness &) const = default;
};

struct ReviewMeasurementAnchorSource {
  ReviewProjectSelection object;
  // Triangle ordinal in the source draw occurrence. Barycentrics and edge
  // corners use the vertex order of localFace, captured before world transforms.
  uint32_t triangle{};
  std::optional<uint32_t> ifcSourceElement;
  std::array<ReviewMeasurementPoint, 3> localFace{};
  ReviewMeasurementPoint barycentric{};
  std::optional<std::array<uint32_t, 2>> edgeCorners;
};

struct ReviewMeasurementAnchor {
  ReviewMeasurementPoint worldPosition{};
  bool fromGeometry{};
  ReviewMeasurementSnapKind snapKind{ReviewMeasurementSnapKind::HitPoint};
  std::string occurrenceLabel;
  std::optional<double> metersPerRendererUnit;
  std::optional<std::array<ReviewMeasurementPoint, 2>> worldEdge;
  std::optional<std::array<ReviewMeasurementPoint, 3>> worldFace;
  std::optional<ReviewMeasurementAnchorSource> source;
  ReviewMeasurementStatus status{ReviewMeasurementStatus::Unverified};
};

struct ReviewMeasurement {
  uint32_t id{};
  std::string name;
  ReviewMeasurementKind kind{ReviewMeasurementKind::TwoPoint};
  bool visible{true};
  ReviewMeasurementDisplayUnit displayUnit{ReviewMeasurementDisplayUnit::Meters};
  ReviewMeasurementCanonicalUnit canonicalUnit{ReviewMeasurementCanonicalUnit::RendererUnits};
  // The exact recorded result and anchors remain available if a reference
  // becomes stale. A display unit change never rewrites the canonical value.
  double canonicalValue{};
  std::optional<double> horizontalDistance;
  std::optional<double> elevationDelta;
  ReviewMeasurementCalibrationStatus calibrationStatus{ReviewMeasurementCalibrationStatus::Unknown};
  std::optional<double> metersPerRendererUnit;
  std::vector<ReviewMeasurementAnchor> anchors;
  ReviewMeasurementStatus status{ReviewMeasurementStatus::Unverified};
  // Counts partition the flat planar anchors, with the outer loop first.
  std::vector<uint32_t> loopVertexCounts;
  ReviewMeasurementPlane plane{ReviewMeasurementPlane::AsDrawn};
  std::optional<ReviewMeasurementRegionBox> regionBox;
  // Each ClosedBoundary anchor records the start and directed edge to the next anchor.
  std::optional<ReviewMeasurementCircle> circle;
  // The anchors record the first contiguous interval of the occurrence (entry, then exit).
  std::optional<ReviewMeasurementThickness> thickness;
};

enum class ReviewSceneAssetKind { Gltf, Bim, Image, VideoFile, CameraSession };

struct ReviewSceneAsset {
  std::string id;
  ReviewSceneAssetKind kind{ReviewSceneAssetKind::Gltf};
  // Load resolves this against the project folder. Dependencies are relative to the asset.
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  std::vector<ReviewProjectDependency> dependencies;
  std::optional<double> metresPerSourceUnit;
  std::optional<uint32_t> gltfScene;
  uint32_t width{}, height{}; // Declared source pixel dimensions for Image assets.
  bool operator==(const ReviewSceneAsset &) const = default;
};

enum class ReviewSceneNodeKind { Model, Point, Polyline, Sign, Image, Note, Video };

struct ReviewSceneAttachment {
  // Authored model instance and its asset ID, or a legacy model source key
  // when instance is absent. The occurrence is scoped to the saved revision.
  std::optional<uint64_t> instance;
  std::string sourceKey;
  ContentFingerprint revision;
  std::string occurrence;
  std::array<double, 16> fallbackWorld{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  bool operator==(const ReviewSceneAttachment &) const = default;
};

struct ReviewSceneVideo {
  std::string robotId, cameraId; // Empty for a standalone video file.
  int64_t positionNs{};
  bool sessionTime{};
  double speed{1.0};
  bool operator==(const ReviewSceneVideo &) const = default;
};

struct ReviewSceneNode {
  uint64_t id{};
  std::string name;
  ReviewSceneNodeKind kind{ReviewSceneNodeKind::Point};
  bool visible{true};
  std::optional<uint64_t> parent;
  std::optional<std::string> asset;
  // Column-major affine matrix from node-local coordinates into its parent,
  // attached occurrence, or world when neither reference is assigned.
  std::array<double, 16> localTransform{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  std::vector<std::array<double, 3>> vertices; // Node-local points.
  std::string text;
  std::array<double, 2> dimensions{1, 1}; // Full local width and height of a sign, image or video.
  std::optional<ReviewSceneAttachment> attachment;
  std::optional<ReviewSceneVideo> video;
  bool operator==(const ReviewSceneNode &) const = default;
};

struct ReviewSceneObjects {
  std::vector<ReviewSceneAsset> assets;
  std::vector<ReviewSceneNode> nodes;
  bool operator==(const ReviewSceneObjects &) const = default;
};

inline constexpr size_t kMaxReviewSceneAssets = 1024;
inline constexpr size_t kMaxReviewSceneNodes = 8192;
inline constexpr size_t kMaxReviewSceneVerticesPerNode = 4096;
inline constexpr size_t kMaxReviewSceneVertices = 65536;
inline constexpr size_t kMaxReviewSceneTextBytes = 16384;
inline constexpr size_t kMaxReviewSceneOccurrenceBytes = 4096;

// Validate an authored snapshot before replacing the current project objects.
void ValidateReviewSceneObjects(const ReviewSceneObjects &objects);

enum class ReviewCameraSource { Live, File, Archive };

struct ReviewCameraTile {
  uint64_t id{};
  ReviewCameraSource source{};
  std::optional<std::string> asset;
  std::string robotId, cameraId;
  int64_t positionNs{};
  bool followSession{};
  double speed{1.0};
  bool holdLastFrameAtEnd{};
  bool operator==(const ReviewCameraTile &) const = default;
};

struct ReviewCameraLayout {
  std::vector<ReviewCameraTile> tiles;
  std::optional<std::string> sessionAsset;
  std::optional<uint64_t> pinnedTile;
  uint32_t columns{2};
  bool visible{};
  int64_t sessionPositionNs{};
  double sessionSpeed{1.0};
  bool operator==(const ReviewCameraLayout &) const = default;
};

inline constexpr size_t kMaxReviewCameraTiles = 8;

struct ReviewInspectionEvidence {
  uint32_t measurementId{};
  std::string sessionAsset;
  ContentFingerprint revision;
  std::string robotId, cameraId;
  int64_t timeNs{};
  bool sessionTime{}; // Otherwise timeNs uses the track's independent media clock.
  bool operator==(const ReviewInspectionEvidence &) const = default;
};

struct ReviewProject {
  std::vector<ReviewProjectSource> sources;
  std::string viewpointXml;
  std::string viewpointStateXml;
  std::optional<ReviewProjectSelection> selection;
  std::vector<std::filesystem::path> annotationPaths;
  std::vector<ReviewMeasurement> measurements;
  std::vector<InspectionCharacteristic> inspectionChecks;
  std::vector<ReviewExplosionView> explosionViews;
  std::vector<ReviewAssemblyParts> assemblyParts;
  // Playback settings describe the captured IFC revision. A relink can
  // preserve this record while the editor suspends it for the new revision.
  std::optional<BimConstructionSchedule> constructionSchedule;
  ReviewSceneObjects sceneObjects;
  std::optional<ReviewCameraLayout> cameraLayout;
  std::vector<ReviewInspectionEvidence> inspectionEvidence;
  std::optional<BimTakeoffRecord> takeoff;
  std::vector<BimCoordinationCheck> coordinationChecks;
};

enum class ReviewProjectSourceStatus { Identical, Missing, Changed, Unreadable };

struct ReviewProjectSourceInspection {
  ReviewProjectSourceStatus status{ReviewProjectSourceStatus::Unreadable};
  std::filesystem::path path;
  std::optional<ContentFingerprint> fingerprint;
  std::filesystem::path problemPath;
  std::string message;
};

// Includes recorded dependencies in the selection revision, irrespective of their list order.
[[nodiscard]] ContentFingerprint ReviewProjectSourceRevision(const ReviewProjectSource &source);

// The asset file path and ID do not affect its content and import revision.
[[nodiscard]] ContentFingerprint ReviewSceneAssetRevision(const ReviewSceneAsset &asset);

// Probe the stored source or a proposed replacement without changing the project.
// The main file fingerprint is returned even when a recorded dependency fails verification.
[[nodiscard]] ReviewProjectSourceInspection InspectReviewProjectSource(
    const ReviewProjectSource &source, const std::filesystem::path &proposedPath = {},
    std::stop_token stop = {});

// Output fingerprints cover the exact successfully read or published bytes.
[[nodiscard]] ReviewProject LoadReviewProject(const std::filesystem::path &path,
                                              ContentFingerprint *fileFingerprint = nullptr);

enum class ReviewProjectLocalStatus { Identical, Changed, Missing, Unreadable, Available, Unresolved };

struct ReviewProjectLocalCheck {
  std::string pointer;
  ReviewProjectLocalStatus status;
  std::filesystem::path path;
  std::string message;
};

enum class ReviewProjectValidationStage { Input, Structure, Semantic, Valid };

struct ReviewProjectValidation {
  std::optional<uint32_t> projectVersion;
  ReviewProjectValidationStage stage{ReviewProjectValidationStage::Input};
  // JSON Pointer to the affected field or enclosing record. Empty means root.
  std::string pointer;
  std::string message;
  bool inspected{};
  std::vector<ReviewProjectLocalCheck> checks;

  [[nodiscard]] bool manifestValid() const { return stage == ReviewProjectValidationStage::Valid; }
};

// Reads the manifest through the native loader. Only inspectLocal enables
// probing referenced files, and their state never changes manifest validity.
[[nodiscard]] ReviewProjectValidation ValidateReviewProjectFile(
    const std::filesystem::path &path, bool inspectLocal = false);

void SaveReviewProject(const std::filesystem::path &path, const ReviewProject &project,
                       ContentFingerprint *fileFingerprint = nullptr);
// Use the same portable representation for in-memory dirty comparisons.
[[nodiscard]] ContentFingerprint FingerprintReviewProject(const ReviewProject &project);

// Checks ordered source edges in the captured or freshly resolved world frame.
[[nodiscard]] bool HasClosedReviewMeasurementBoundary(std::span<const ReviewMeasurementAnchor> anchors);

[[nodiscard]] std::string_view ReviewMeasurementStatusLabel(ReviewMeasurementStatus status);
[[nodiscard]] std::string ExportReviewMeasurementsCsv(std::span<const ReviewMeasurement> measurements);
void SaveReviewMeasurementsCsv(const std::filesystem::path &path, const ReviewProject &project);
[[nodiscard]] std::string ExportReviewInspectionCsv(const ReviewProject &project);
void SaveReviewInspectionCsv(const std::filesystem::path &path, const ReviewProject &project,
                             const std::filesystem::path &projectPath = {}, bool replaceExisting = true);

}  // namespace container::util
