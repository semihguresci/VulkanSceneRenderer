#pragma once
#include "Container/renderer/core/RenderOverlay.h"
#include "Container/renderer/lighting/SkySettings.h"
#include "Container/renderer/effects/DisplayGrade.h"
#include "Container/renderer/effects/GaussianSplatFootprintFilter.h"
#include "Container/renderer/effects/OpenVdbVolumeSettings.h"
#include "Container/renderer/effects/VolumetricFogSettings.h"
#include "Container/renderer/lighting/DdgiSettings.h"
#include "Container/renderer/lighting/DdgiBimRoomPlan.h"
#include "Container/renderer/raytracing/RayShadowSettings.h"
#include "Container/renderer/pathtracing/ReferencePathLensSettings.h"
#include "Container/renderer/pathtracing/ReferencePathDisplayMode.h"
#include "Container/renderer/pathtracing/ReferenceRestirMode.h"
#include "Container/renderer/pathtracing/ReferenceGroundSettings.h"
#include "Container/renderer/pathtracing/ReferenceOidnSettings.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
#include <nlohmann/json_fwd.hpp>

#include "Container/common/CommonMath.h"
#include "Container/common/CommonVulkan.h"
#include "Container/geometry/ImportReport.h"
#include "Container/geometry/TerrainEarthworks.h"
#include "Container/renderer/core/AssetStreamingDiagnostics.h"
#include "Container/renderer/bim/BimCoordinationOverlay.h"
#include "Container/renderer/bim/BimDrawingExport.h"
#include "Container/renderer/bim/BimGeoreferenceTransform.h"
#include "Container/renderer/bim/BimModelCompare.h"
#include "Container/renderer/bim/BimMetadata.h"
#include "Container/renderer/bim/BimScheduleExtractor.h"
#include "Container/renderer/bim/BimServiceRouteOverlay.h"
#include "Container/renderer/bim/BimSpatialHierarchy.h"
#include "Container/renderer/bim/BimSunHours.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/MeasurementPlanarArea.h"
#include "Container/renderer/bim/MeasurementRegionSelection.h"
#include "Container/renderer/bim/MeasurementSurfaceSelection.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/ViewportMeasurementAngle.h"
#include "Container/renderer/bim/ViewportMeasurementCircle.h"
#include "Container/renderer/bim/ViewportMeasurementUnits.h"
#include "Container/renderer/lighting/EditableLight.h"
#include "Container/renderer/temporal/TemporalState.h"
#include "Container/renderer/temporal/UpscaleMode.h"
#include "Container/utility/BimConstructionSchedule.h"
#include "Container/utility/BimTakeoffUi.h"
#include "Container/utility/BimCoordination.h"
#include "Container/utility/BimElementSearchCache.h"
#include "Container/utility/BimRelationshipBrowserCache.h"
#include "Container/utility/CameraPlacementUi.h"
#include "Container/utility/PhotoRegistrationUi.h"
#include "Container/utility/DatasetRecipeUi.h"
#include "Container/utility/DatasetCaptureUi.h"
#include "Container/utility/EditorHistoryScope.h"
#include "Container/utility/BimEquipmentUi.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/SurveyDeviation.h"
#include "Container/utility/SurveyRegistration.h"
#include "Container/utility/ReviewProject.h"
#include "Container/utility/ReviewInspectionEvidenceControls.h"
#include "Container/utility/ReviewSceneObjectControls.h"
#include "Container/utility/GuiDebugState.h"
#include "Container/utility/RendererDiagnosticsLogs.h"
#include "Container/utility/PhysicsControls.h"
#include "Container/utility/GltfAnimationControls.h"
#include "Container/utility/GltfMaterialEditRequest.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/SceneHierarchyCache.h"
#include "Container/utility/ResourceCatalogControls.h"
#include "Container/utility/LightEditControls.h"
#include "Container/utility/VideoPlayerControls.h"
#include "Container/utility/SiteReferenceFrame.h"

struct GLFWwindow;
namespace tinygltf { class Model; }
namespace container::ui::assistant {
struct LightIntensityAction;
struct LightIntensityView;
}
namespace container::geometry::vdb { struct ImportOptions; }
namespace container::util {
struct ReviewHandoffPlan;
struct ReviewHandoffVerification;
struct SiteGeologyData;
struct NeuralCaptureFit;
struct SiteSectionGeologyResult;
struct SurveySectionResult;
}

namespace container::scene {
class SceneGraph;
} // namespace container::scene

namespace container::renderer {
enum class BimDisciplinePreset : uint32_t;
enum class BimSemanticColorMode : uint32_t;
enum class BimSnapKind : uint32_t;
enum class RenderTechniqueId;
enum class ScenePrimitiveKind : uint32_t;
struct BimElementProperty;
struct BimElementMetadata;
class BimRelationshipGraph;
struct BimStoreyRange;
struct CullStats;
class GpuHardwareMonitor;
struct RendererTelemetryView;
} // namespace container::renderer

namespace container::ui {

inline constexpr const char* kDatasetRecipeWindow = "Dataset Recipe";
inline constexpr const char* kCaptureJobsWindow = "Capture Jobs";
inline constexpr const char* kDatasetReviewWindow = "Dataset Review";
inline constexpr const char* kAssistantSurfacesWindow = "Assistant Surfaces";
inline constexpr const char* kBimEquipmentWindow = "BIM Equipment";

class OpenVdbAuthoringPanel;
namespace bcf {
struct BcfVisualizationInfo;
struct BcfTopicFolder;
}
namespace detail { class GltfXmpInspector; }

struct GltfInspectorSource {
  const tinygltf::Model* model{};
  std::span<const tinygltf::Image> archiveImages;
  uint64_t generation{};
};

using renderer::GBufferViewMode;
using renderer::isCaptureDiagnosticView;
using renderer::isOitDiagnosticView;
using renderer::ViewportTool;
using renderer::TransformSpace;
using renderer::TransformAxis;

enum class SceneViewportMode : uint32_t {
  Editor = 0,
  RenderPreview = 1,
};

enum class WireframeMode : uint32_t {
  Overlay = 0,
  Full = 1,
};

enum class ComponentAlignmentMode { Points, StraightEdges, PlanarFaces };
enum class ComponentAlignmentTarget { None, Moving, Fixed };
enum class ComponentAlignmentCommand { Begin, Options, PickMoving, PickFixed, Apply, Cancel };

struct ComponentAlignmentOptions {
  ComponentAlignmentMode mode{ComponentAlignmentMode::Points};
  bool reverse{};
  double offsetMeters{};
};

struct ComponentAlignmentRequest {
  ComponentAlignmentCommand command{ComponentAlignmentCommand::Begin};
  ComponentAlignmentOptions options;
};

struct ComponentAlignmentWitness {
  std::string occurrenceLabel;
  glm::dvec3 worldPosition{0.0};
  std::optional<glm::dvec3> worldDirection;
  std::optional<std::array<glm::dvec3, 2>> worldEdge;
  std::optional<std::array<glm::dvec3, 3>> worldFace;
};

struct ComponentAlignmentPreview {
  glm::dvec3 translationWorld{0.0};
  double rotationDegrees{};
  std::optional<glm::dvec3> targetWorldPosition;
  std::vector<std::array<glm::dvec3, 2>> previewEdges;
};

struct ComponentAlignmentUiState {
  bool canStart{}, active{}, canApply{};
  std::string selectedOccurrenceLabel, movingOccurrenceLabel, diagnostic;
  bool diagnosticIsError{};
  ComponentAlignmentTarget picking{ComponentAlignmentTarget::None};
  ComponentAlignmentOptions options;
  std::optional<ComponentAlignmentWitness> moving, fixed;
  std::optional<ComponentAlignmentPreview> preview;
  std::optional<double> metersPerRendererUnit;
};

enum class ExplodedAssemblyCommand { SetFactor, AddSelection, UpdateRule, RemoveRule, SaveView, LoadView, DeleteView };

struct ExplodedAssemblyRequest {
  ExplodedAssemblyCommand command{ExplodedAssemblyCommand::SetFactor};
  uint64_t documentGeneration{};
  double factor{};
  uint32_t ruleId{};
  glm::dvec3 worldDirection{1.0, 0.0, 0.0};
  double distance{1.0};
  std::string viewName;
  bool replaceExisting{};
};

struct ExplodedAssemblyRuleUi {
  uint32_t id{};
  std::string occurrenceLabel;
  glm::dvec3 worldDirection{1.0, 0.0, 0.0};
  double distance{1.0};
};

struct ExplodedAssemblyUiState {
  uint64_t documentGeneration{};
  double factor{};
  bool isExploded{};
  std::string selectionLabel, selectionDiagnostic;
  bool canAddSelection{};
  std::vector<ExplodedAssemblyRuleUi> rules;
  std::vector<std::string> viewNames;
  std::optional<uint32_t> focusRuleId;
  std::string diagnostic;
  bool diagnosticIsError{}, busy{};
};

struct AssemblyPartsRowUi {
  std::string key, name, partId;
  std::optional<uint32_t> itemNumber;
  uint32_t total{}, visible{}, unresolved{};
};

struct AssemblyPartsHierarchyRowUi {
  AssemblyPartsRowUi row;
  std::optional<std::string> branchScope;
  uint32_t depth{};
  bool branch{};
};

enum class AssemblyPartsCommand { SelectRow, MapSelected, RestartNumbering, ExportCsv, SetCallouts };

struct AssemblyPartsRequest {
  AssemblyPartsCommand command{AssemblyPartsCommand::SelectRow};
  uint64_t documentGeneration{};
  std::string rowKey;
  std::optional<std::string> branchScope;
  std::string partId, path;
  bool replaceExisting{}, showCallouts{};
};

struct AssemblyPartsUiState {
  uint64_t documentGeneration{};
  std::vector<AssemblyPartsRowUi> flatRows;
  std::vector<AssemblyPartsHierarchyRowUi> hierarchyRows;
  std::string selectedRowKey, selectedOccurrenceLabel, selectionDiagnostic, diagnostic;
  std::optional<std::string> selectedBranchScope;
  bool canMapSelected{}, numberingNeedsRestart{}, canExport{}, diagnosticIsError{}, busy{}, showCallouts{};
};

struct AssemblyPartsOverlayOccurrence {
  std::optional<uint32_t> itemNumber;
  glm::dvec3 worldBoundsMin{0.0}, worldBoundsMax{0.0};
  bool highlighted{};
};

struct MeasurementCandidate {
  container::renderer::MeasurementSnapKind kind{};
  glm::dvec3 worldPosition{0.0};
  std::string occurrenceLabel{};
  std::optional<double> metersPerRendererUnit{};
  std::optional<glm::dvec3> projectCoordinates{};
  std::optional<std::array<glm::dvec3, 2>> worldEdge{};
  std::optional<std::array<glm::dvec3, 3>> worldFace{};
  std::optional<container::util::ReviewMeasurementAnchorSource> annotationSource{};
};

using SurfaceSelectionOperation = container::renderer::MeasurementSurfaceOperation;
enum class SurfaceSelectionAction { Grow, Shrink, Clear, Undo, ApplyBox, FitBox, MeasureBox, FitCircleBoundaries };

struct MeasurementCircleBoundary {
  std::string label;
  renderer::ViewportMeasurementCircle fit;
  std::vector<glm::dvec3> samples;
  std::optional<util::ReviewMeasurement> annotation;
  renderer::MeasurementScale scale{};
};

struct MeasurementThicknessControls {
  util::ReviewMeasurementThicknessMode directionMode{util::ReviewMeasurementThicknessMode::InwardNormal};
  glm::dvec3 worldDirection{0.0, 0.0, -1.0};
};

struct MeasurementThicknessPreview {
  std::string diagnostic, occurrenceLabel;
  std::optional<glm::dvec3> entry, exit, direction;
  std::optional<double> distanceWorld;
  renderer::MeasurementScale scale{};
  std::optional<util::ReviewMeasurement> annotation;
};

struct SurfaceMeasurementAnnotationRequest {
  container::util::ReviewMeasurementKind kind{};
  container::util::ReviewMeasurementPlane plane{};
  container::util::ReviewMeasurementDisplayUnit displayUnit{};
  std::optional<double> declaredScale;
  std::optional<uint32_t> replaceId;
};

struct SurfaceSelectionControls {
  container::renderer::MeasurementSurfacePickMode mode{
      container::renderer::MeasurementSurfacePickMode::Triangle};
  container::renderer::MeasurementSurfaceFilter filter{
      container::renderer::MeasurementSurfaceFilter::All};
  SurfaceSelectionOperation operation{SurfaceSelectionOperation::Replace};
  double creaseDegrees{30.0};
  container::renderer::MeasurementRegionMode regionMode{container::renderer::MeasurementRegionMode::Click};
  container::renderer::MeasurementRegionTarget regionTarget{container::renderer::MeasurementRegionTarget::Faces};
  container::renderer::MeasurementRegionVisibility regionVisibility{container::renderer::MeasurementRegionVisibility::Visible};
  container::renderer::MeasurementRegionBoxRule boxRule{container::renderer::MeasurementRegionBoxRule::Intersects};
  container::renderer::MeasurementRegionBox regionBox{};
};

struct SurfaceSolidVolumeSummary {
  std::string label;
  std::optional<double> materialVolumeWorld;
  size_t cavityCount{};
  std::string diagnostic;
};

struct SurfaceSelectionSummary {
  size_t faces{};
  size_t connectedComponents{};
  size_t openComponents{};
  size_t closedComponents{};
  size_t nonManifoldComponents{};
  size_t openSourceComponents{};
  size_t closedSourceComponents{};
  size_t nonManifoldSourceComponents{};
  size_t boundaryLoops{};
  size_t boundaryEdges{};
  size_t nonManifoldEdges{};
  size_t occurrences{};
  bool canUndo{false};
  double surfaceAreaWorld{};
  std::array<double, 3> projectedAreasWorld{};
  std::vector<double> boundaryLoopLengthsWorld;
  container::renderer::MeasurementScale measurementScale{};
  std::vector<SurfaceSolidVolumeSummary> solids;
  size_t volumeMatchedSeams{};
};

enum class MeasurementBoxResultState { Ready, Empty, Invalid };

struct MeasurementBoxSummary {
  MeasurementBoxResultState state{MeasurementBoxResultState::Ready};
  double clippedSurfaceAreaWorld{};
  double boundaryToleranceWorld{};
  size_t clippedFaceCount{};
  bool previewTruncated{};
  std::vector<SurfaceSolidVolumeSummary> solids;
  container::renderer::MeasurementScale measurementScale{};
  std::string diagnostic;
};

enum class ViewportGesture : uint32_t {
  None = 0,
  FlyLook = 1,
  Orbit = 2,
  Pan = 3,
  TransformDrag = 4,
  MeasurementRegion = 5,
};

enum class ViewportNavigationStyle : uint32_t {
  Revit = 0,
  Blender = 1,
};

enum class CameraProjectionMode : uint32_t {
  Perspective = 0,
  Orthographic = 1,
};

enum class CameraViewPreset : uint32_t {
  Front = 0,
  Back = 1,
  Right = 2,
  Left = 3,
  Top = 4,
  Bottom = 5,
};

struct RenderEngineOption {
  container::renderer::RenderTechniqueId id{};
  std::string label{};
  bool available{true};
  std::string unavailableReason{};
};

struct ModelMergeRequest {
  std::string parentName{"Imported scene"};
  std::optional<int> incomingScene{};
  glm::mat4 placementMatrix{1.0f};
  // Capture/script placements keep their authored precision for source export;
  // ordinary GUI transforms omit this and retain their binary32 values.
  std::optional<std::array<double, 16>> authoredPlacementMatrix{};
};

struct ModelLoadRequest {
  std::string path{};
  float importScale{1.0f};
  std::string label{};
  bool unload{false};
  std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions;
  // Replacement uses importScale; merges inherit the current session scale.
  std::optional<ModelMergeRequest> merge{};
};

enum class ReviewProjectCommand { Open, Save, InspectRelink, ConfirmRelink, CancelRelink, AttachAnnotation };

struct ReviewProjectRequest {
  ReviewProjectCommand command{ReviewProjectCommand::Open};
  std::string path;
  std::string sourceKey;
};

struct ReviewHandoffRequest {
  enum class Action { Preview, Collect, Verify, Cancel };
  Action action{};
  uint64_t generation{};
  std::filesystem::path directory;
  bool includeMedia{};
};

struct ReviewHandoffUiState {
  uint64_t generation{};
  bool canPreview{}, stopping{};
  std::optional<ReviewHandoffRequest::Action> running;
  uint64_t copiedBytes{};
  std::shared_ptr<const util::ReviewHandoffPlan> preview;
  std::shared_ptr<const util::ReviewHandoffVerification> verification;
  std::string publishedProject, verifiedDirectory, diagnostic;
};

enum class ReviewInspectionCommand { AddCharacteristic, AttachMeasurement, AttachSurvey, ExportCsv, RemoveCharacteristic };

struct ReviewInspectionRequest {
  ReviewInspectionCommand command{ReviewInspectionCommand::AddCharacteristic};
  util::InspectionCharacteristic characteristic;
  uint32_t characteristicId{};
  std::optional<uint32_t> measurementId;
  std::string path;
  bool replaceExisting{};
};

struct ReviewInspectionRow {
  util::InspectionCharacteristic characteristic;
  util::InspectionEvaluation evaluation;
};

struct ReviewInspectionUiState {
  uint64_t documentGeneration{};
  std::vector<ReviewInspectionRow> rows;
  std::optional<uint32_t> focusId;
  std::string statusMessage;
  bool statusIsError{};
  bool busy{};
};

enum class ReviewInspectionEvidenceScope { All, OutOfTolerance, SelectedOccurrence };

struct ReviewInspectionEvidenceResult {
  uint32_t id{};
  std::string name;
  util::InspectionUnit unit{};
  util::InspectionEvaluation evaluation;
  std::optional<uint32_t> measurementId;
  std::optional<util::ReviewMeasurementStatus> measurementStatus;
};

struct ReviewInspectionEvidenceResults {
  uint64_t documentGeneration{};
  std::vector<ReviewInspectionEvidenceResult> rows;
  std::string statusMessage;
  bool statusIsError{};
};

struct ReviewInspectionEvidenceOccurrence {
  size_t anchorIndex{};
  std::string label;
  bool available{};
};

struct ReviewInspectionEvidenceDetail {
  std::optional<uint32_t> measurementId;
  std::string measurementName;
  std::optional<double> recordedValue;
  std::string recordedUnit;
  std::vector<util::InspectionSourceRevision> revisions;
  std::vector<ReviewInspectionEvidenceOccurrence> occurrences;
  std::optional<util::ReviewInspectionEvidence> link;
  std::optional<ReviewInspectionCameraEvidence> camera;
  std::vector<ReviewInspectionCameraCandidate> candidates;
};

enum class ReviewInspectionEvidenceAction { FocusOccurrence, OpenMeasurement, OpenRecording, LinkRecording, UnlinkRecording };

struct ReviewInspectionEvidenceRequest {
  ReviewInspectionEvidenceAction action{};
  uint32_t characteristicId{};
  size_t anchorIndex{};
  std::optional<util::ReviewInspectionEvidence> recording;
};

enum class ReviewProjectSourceStatus { Ready, Missing, Changed, Unsupported, Failed, Pending };

struct ReviewProjectSourceRow {
  std::string key;
  std::string label;
  std::string path;
  ReviewProjectSourceStatus status{ReviewProjectSourceStatus::Pending};
  std::string diagnostic;
};

enum class ReviewProjectRelinkMatch { Identical, Changed, Invalid };

struct ReviewProjectRelinkUiState {
  std::string sourceKey;
  std::string replacementPath;
  ReviewProjectRelinkMatch match{ReviewProjectRelinkMatch::Invalid};
  std::string diagnostic;
};

struct ReviewProjectUiState {
  ReviewHandoffUiState handoff;
  std::string path;
  bool busy{};
  bool canSave{};
  std::string diagnostic;
  std::vector<ReviewProjectSourceRow> sources;
  std::optional<ReviewProjectRelinkUiState> pendingRelink;
  std::vector<std::string> unresolvedReferences;
  std::vector<std::string> annotationReferences;
};

enum class ReviewRecoveryCommand { Inspect, Recover, Discard, Dismiss, Refresh };

struct ReviewRecoveryRequest {
  ReviewRecoveryCommand command{ReviewRecoveryCommand::Refresh};
  std::string candidateId;
};

struct ReviewRecoveryCandidateRow {
  std::string id;
  std::string label;
  std::string projectPath;
  std::string timestamp;
  std::string diagnostic;
  bool unavailable{};
};

struct ReviewRecoveryInspection {
  std::string candidateId;
  std::vector<std::string> sourceIssues;
  std::string diagnostic;
};

struct ReviewRecoveryUiState {
  std::vector<ReviewRecoveryCandidateRow> candidates;
  std::optional<ReviewRecoveryInspection> inspection;
  bool busy{};
  bool offerOnStartup{};
  bool dirty{};
  bool recovered{};
  std::string diagnostic;
  bool nativeSceneDirty{};
};

enum class SceneNodeAuthoringAction { Rename, CreateEmpty, DeleteSubtree, DuplicateSubtree, MakeEditable };

struct SceneNodeAuthoringRequest {
  SceneNodeAuthoringAction action{SceneNodeAuthoringAction::Rename};
  uint64_t graphIdentity{};
  uint32_t node{std::numeric_limits<uint32_t>::max()};
  std::string name{};
  uint64_t nodeIncarnation{};
};

struct SceneNodeAuthoringUiState {
  SceneNodeAuthoringRequest request{};
  uint64_t hierarchyRevision{};
  uint32_t popupId{};
  bool openRequested{false};
  std::string error{};
};

// One fixed-height hierarchy text editor. The bounded buffer holds only the
// actual node name, never the cache's decorated display label.
struct SceneNodeInlineRenameUiState {
  uint64_t graphIdentity{}, hierarchyRevision{}, session{};
  uint32_t node{std::numeric_limits<uint32_t>::max()}, inputId{};
  std::array<char, 4097> name{};
  std::string originalName{}, error{};
  bool active{}, focusRequested{}, revealRequested{}, hadFocus{};
};

struct MaterialInspectorTarget {
  uint64_t graphIdentity{}, assetIdentity{}, authoredRevision{};
  uint32_t selectedGraphNode{UINT32_MAX}, bindingGraphNode{UINT32_MAX}, runtimeMaterial{UINT32_MAX};
  int32_t sourceMaterial{-1};
  bool operator==(const MaterialInspectorTarget&) const = default;
};
struct MaterialBindingChoice {
  uint32_t graphNode{UINT32_MAX}, runtimeMaterial{UINT32_MAX};
  int32_t sourceMaterial{-1};
  std::string label;
};
// Explicit source/runtime identity pairs supplied by the scene owner. A
// runtime-only entry keeps sourceMaterial == -1; UI never reconstructs source
// records or texture provenance from a packed material or deduplicated handles.
struct MaterialAssignmentChoice {
  int32_t sourceMaterial{-1};
  uint32_t runtimeMaterial{UINT32_MAX};
  std::string label;
};
// Catalog actions are independent of graph selection. These are weak revision
// guards and explicit identity pairs, never resource-retaining capabilities.
struct MaterialCatalogTarget {
  uint64_t graphIdentity{},assetIdentity{},authoredRevision{},materialRevision{};
  uint32_t runtimeMaterial{UINT32_MAX};
  int32_t sourceMaterial{-1};
  bool operator==(const MaterialCatalogTarget&) const = default;
};
struct MaterialCatalogSelectionRequest {
  MaterialCatalogTarget target;
  int32_t sourceMaterial{-1};
  uint32_t runtimeMaterial{UINT32_MAX};
};
struct MaterialRetirementRequest { MaterialCatalogTarget target; };
struct MaterialInspectorNumeric {
  std::array<double,4> authored{}, evaluated{}, defaults{};
  uint8_t components{};
  bool present{}, animated{};
};
struct MaterialTextureChoice {
  uint32_t sourceTexture{UINT32_MAX};
  int32_t evaluatedTexture{-1};
  std::string label, file;
  // The owner can prepare this role, including a retained archive-only image.
  bool colorAvailable{}, dataAvailable{};
};
struct MaterialInspectorTexture {
  bool available{}, bound{}, srgb{}, mappingEditable{}, samplerEditable{}, channelEditable{};
  int32_t authoredTexture{-1}, evaluatedTexture{-1};
  std::string label, file, error, sourceField;
  uint32_t texCoord{}, channel{4};
  std::array<double,2> offset{0.,0.}, scale{1.,1.};
  double rotation{};
  container::material::MaterialTextureSamplerDescription sampler;
  std::optional<container::geometry::gltf::GltfMaterialTextureSlot> coupledSlot;
};
struct MaterialInspectorSnapshot {
  MaterialInspectorTarget target;
  bool available{};
  uint32_t sharedUsers{};
  std::string name, error;
  container::geometry::gltf::GltfMaterialAlphaMode alphaMode{};
  bool doubleSided{};
  std::array<MaterialInspectorNumeric,size_t(container::geometry::gltf::GltfMaterialProperty::Count)> numeric{};
  std::array<bool,size_t(container::geometry::gltf::GltfMaterialExtension::Count)> extensions{}, animatedExtensions{};
  std::vector<MaterialBindingChoice> choices;
  // Binding actions are independent of factor editing: an implicit/runtime
  // material can receive an existing material even when available is false.
  // The coordinator advertises capabilities only after proving provenance.
  std::vector<MaterialAssignmentChoice> assignmentChoices;
  std::vector<MaterialAssignmentChoice> catalogChoices;
  MaterialCatalogTarget catalogTarget;
  bool materialRetirementAvailable{};
  std::string materialRetirementReason,materialCatalogError;
  bool bindingOperationsAvailable{}, makeUniqueAvailable{};
  std::string bindingOperationsError;
  std::array<MaterialInspectorTexture,size_t(container::geometry::gltf::GltfMaterialTextureSlot::Count)> textureSlots{};
  std::vector<MaterialTextureChoice> textureChoices;
  uint64_t resourceRevision{};
  bool textureEditingAvailable{};
  std::string textureEditingError;
  std::string editBlockedReason;
  std::string editError;
};
// Reads only registered numeric leaves, flags and a bounded name/choice list.
// No raw metadata, resource table or source-record pointers survive this call.
[[nodiscard]] MaterialInspectorSnapshot BuildMaterialInspectorSnapshot(
    MaterialInspectorTarget target, const tinygltf::Material& authored,
    const tinygltf::Material& evaluated, uint32_t sharedUsers,
    std::span<const MaterialBindingChoice> choices = {},
    std::span<const bool> animatedProperties = {},
    std::span<const bool> animatedExtensions = {});
struct QueuedMaterialEdit {
  MaterialInspectorTarget target;
  container::material::GltfMaterialEditRequest request;
};
struct QueuedMaterialTextureEdit {
  MaterialInspectorTarget target;
  container::material::GltfMaterialTextureEditRequest request;
};
struct MaterialBindingSelectionRequest {
  MaterialInspectorTarget target;
  uint32_t bindingGraphNode{UINT32_MAX};
};
enum class MaterialBindingOperation : uint8_t { Assign, MakeUnique };
struct MaterialBindingOperationRequest {
  MaterialInspectorTarget target;
  MaterialBindingOperation operation{MaterialBindingOperation::Assign};
  // Assign: explicit destination pair from assignmentChoices. MakeUnique:
  // exact selected pair to duplicate; the backend allocates the new identity.
  int32_t sourceMaterial{-1};
  uint32_t runtimeMaterial{UINT32_MAX};
  std::optional<std::string> name;
};

struct OpenVdbSequenceControls {
  bool available{false}, paused{false}, loop{true};
  float speed{1.0f};
  uint32_t frameIndex{0}, frameCount{0};
  uint64_t cachedBytes{0};
  bool asynchronous{false}, loading{false}, uploading{false};
  uint32_t displayedFrameIndex{0};
};

struct ViewportInteractionState {
  ViewportTool tool{ViewportTool::Select};
  TransformSpace transformSpace{TransformSpace::Local};
  TransformAxis transformAxis{TransformAxis::Free};
  TransformAxis hoverTransformAxis{TransformAxis::Free};
  ViewportNavigationStyle navigationStyle{ViewportNavigationStyle::Revit};
  ViewportGesture gesture{ViewportGesture::None};
  bool transformSnapEnabled{false};
};

struct ViewportNavigationState {
  CameraProjectionMode projectionMode{CameraProjectionMode::Perspective};
  glm::vec3 cameraRight{1.0f, 0.0f, 0.0f};
  glm::vec3 cameraUp{0.0f, 1.0f, 0.0f};
  glm::vec3 cameraForward{0.0f, 0.0f, -1.0f};
};

struct WireframeSettings {
  bool enabled{false};
  WireframeMode mode{WireframeMode::Overlay};
  bool depthTest{true};
  glm::vec3 color{0.0f, 1.0f, 0.0f};
  float lineWidth{1.0f};
  float overlayIntensity{0.85f};
};

struct TransformControls {
  glm::vec3 position{0.0f, 0.0f, 0.0f};
  glm::vec3 rotationDegrees{0.0f, 0.0f, 0.0f};
  glm::vec3 scale{1.0f, 1.0f, 1.0f};
};

struct BimFilterState {
  bool typeFilterEnabled{false};
  std::string type{};
  bool storeyFilterEnabled{false};
  std::string storey{};
  bool materialFilterEnabled{false};
  std::string material{};
  bool disciplineFilterEnabled{false};
  std::string discipline{};
  bool phaseFilterEnabled{false};
  std::string phase{};
  bool fireRatingFilterEnabled{false};
  std::string fireRating{};
  bool loadBearingFilterEnabled{false};
  std::string loadBearing{};
  bool statusFilterEnabled{false};
  std::string status{};
  bool drawBudgetEnabled{false};
  uint32_t drawBudgetMaxObjects{0};
  bool isolateSelection{false};
  bool hideSelection{false};
  container::renderer::BimDisciplinePreset disciplinePreset{
      static_cast<container::renderer::BimDisciplinePreset>(0u)};
  std::string storeyId{};
};

struct BimPhaseTimelineUiState {
  bool enabled{false};
  uint32_t activePhaseIndex{0};
  bool showExisting{true};
  bool showNew{true};
  bool showDemolished{false};
  bool ghostFuture{false};
};

struct BimConstructionScheduleUiRow {
  std::string taskId, action, dates, mapping;
  util::BimScheduleTaskState plannedState{util::BimScheduleTaskState::Unknown};
  util::BimScheduleTaskState actualState{util::BimScheduleTaskState::Unknown};
  std::vector<uint32_t> targets;
};

struct BimConstructionScheduleUiState {
  std::string sourcePath, diagnostic;
  bool diagnosticIsError{}, enabled{}, canEnable{};
  util::BimScheduleTrack track{util::BimScheduleTrack::Planned};
  std::optional<int32_t> firstDate, lastDate, activeDate;
  std::vector<BimConstructionScheduleUiRow> rows;
};

struct BimConstructionScheduleUiRequests {
  std::optional<std::string> importPath;
  bool clear{};
  std::optional<bool> enabled;
  std::optional<util::BimScheduleTrack> track;
  std::optional<int32_t> activeDate;
  std::optional<uint32_t> selectObjectIndex;
};

enum class BimRevisionDisplay { Before, After, Both };

struct BimRevisionCompareStart {
  double lengthToleranceMeters{};
  std::string propertySet;
};

struct BimRevisionCompareUiRequests {
  bool captureBaseline{}, cancel{}, clear{};
  std::optional<std::string> loadRevisedPath;
  std::optional<BimRevisionCompareStart> compare;
  std::optional<size_t> selectRow, frameRow;
  std::optional<BimRevisionDisplay> display;
  std::optional<bool> isolate;
  std::optional<std::string> exportPath;
};

struct BimRevisionCompareUiRow {
  renderer::BimModelCompareChange change;
  std::string displayName;
  bool beforeGeometry{}, afterGeometry{};
};

struct BimRevisionCompareUiState {
  bool canCaptureBaseline{}, canCompare{}, running{}, reportReady{};
  std::string baselinePath, revisedPath, diagnostic;
  bool diagnosticIsError{};
  std::vector<BimRevisionCompareUiRow> rows;
  std::optional<size_t> selectedRow;
  BimRevisionDisplay display{BimRevisionDisplay::Both};
  bool isolated{};
};

enum class BimIdsUiFindingStatus { Passed, Failed, NotApplicable, Unsupported, Invalid };

struct BimIdsValidationUiRow {
  BimIdsUiFindingStatus status{BimIdsUiFindingStatus::Invalid};
  std::string specificationName, specificationId, requirementId, facet, expected, observed, reason;
  std::string elementName, elementIdentity;
  bool canFrame{}, canExportBcf{};
};

struct BimIdsValidationUiState {
  bool canRun{}, running{}, reportReady{};
  std::string modelPath, idsPath, outcome, diagnostic;
  bool diagnosticIsError{};
  std::vector<BimIdsValidationUiRow> findings;
  std::optional<size_t> selectedFinding;
};

struct BimIdsValidationUiRequests {
  std::optional<std::string> loadIdsPath;
  bool run{}, cancel{}, clear{};
  std::optional<size_t> selectFinding, frameFinding;
  std::optional<std::string> exportJsonPath, exportBcfPath;
};

enum class IfcSourcesCommand {
  Add, Rename, SetVisibility, Reload, ApplyPlacement, Open, Save, Cancel, Close,
  SetSiteFrame, AddSiteLayer, RemoveSiteLayer, SaveSiteCheck, RemoveSiteCheck,
  SetTerrainWindow, SetTerrainVisibility, ExportTerrainSamples, SetSiteSection, LocateSiteSection,
  SetSiteMapLayer, MoveSiteMapLayer, LocateSiteMap,
  ImportSurvey, OpenSurvey, SaveSurvey, FitSurvey, SetSurveyPose, SetSurveyVisibility,
  LocateSurveySample, UndoSurvey, RedoSurvey, RemoveSurvey,
  AnalyzeSurveyDeviation, SetSurveyDeviationDisplay, ExportSurveyDeviation, ExportSiteSectionObservations,
  AnalyzeEarthworks, CancelEarthworks, ExportEarthworks,
  RegisterNeuralCapture, SetNeuralCaptureVisibility, FrameNeuralCapture,
  RetryGaussianTiles,
  SetRadianceFieldPlacement, PreviewNeuralCamera, ExitNeuralCamera, SetNeuralCaptureExclusionRegions,
  SetSiteLayerHeightConversion
};

enum class SurveyDeviationDisplay { Original, Tolerance, Coverage };

struct IfcSiteMapLocate {
  std::array<double, 2> eastNorthMetres{};
  double toleranceMetres{};
};

struct IfcSiteSectionLocate {
  uint64_t revision{};
  double stationMetres{}, elevationMetres{};
  std::optional<size_t> ifcSegment;
  std::optional<uint32_t> surveySampleIndex;
  uint64_t surveyRevision{};
  bool snapToTerrain{true};
};

struct IfcEarthworksRequest {
  std::string existingLayerKey, proposedLayerKey;
  geometry::TerrainEarthworksSettings settings;
};

struct IfcSourcesRequest {
  IfcSourcesCommand command{IfcSourcesCommand::Add};
  uint64_t documentGeneration{};
  std::string sourceKey, path, name;
  bool visible{};
  std::optional<glm::dmat4> projectFromSourceMetres;
  std::optional<double> declaredMetresPerSourceUnit;
  std::optional<util::SiteFrame> siteFrame;
  std::optional<util::SiteLayer> siteLayer;
  std::optional<util::SiteCheckPoint> siteCheck;
  size_t siteCheckIndex{};
  bool useSitePick{};
  std::optional<util::SiteTerrainSettings> terrainSettings;
  std::optional<util::SiteSection> siteSection;
  std::optional<IfcSiteSectionLocate> siteSectionLocate;
  std::optional<util::SiteMapLayerSettings> siteMapLayer;
  int siteMapMove{};
  std::optional<IfcSiteMapLocate> siteMapLocate;
  util::SurveyProfile surveyProfile;
  std::vector<util::SurveyLandmark> surveyLandmarks;
  std::optional<util::SiteMatrix> surveyTransform;
  uint32_t surveySampleIndex{};
  std::optional<util::SurveyDeviationSettings> surveyDeviationSettings;
  SurveyDeviationDisplay surveyDeviationDisplay{SurveyDeviationDisplay::Original};
  std::string surveyDeviationOccurrence;
  bool surveyDeviationPair{};
  bool sectionSurveyMatchedOnly{};
  std::optional<IfcEarthworksRequest> earthworks;
  uint64_t earthworksRevision{};
  std::optional<util::SiteNeuralCapturePlacement> radiancePlacement;
  std::vector<util::SiteNeuralCaptureExclusionRegion> neuralCaptureExclusionRegions;
  bool discardHeightConversions{};
  std::optional<util::SiteVerticalConversion> siteHeightConversion;
};

struct IfcSourcesUiRow {
  std::string key, name, path;
  bool visible{}, busy{}, placed{};
  std::string status, diagnostic;
  std::optional<double> metresPerSourceUnit;
  bool unitManual{};
  std::string coordinateEvidence;
  std::optional<glm::dmat4> projectFromSourceMetres;
  std::string horizontalReference, verticalReference;
  std::optional<double> mapMetresPerUnit;
};

struct IfcTerrainLayerUiState {
  std::string key, status, diagnostic;
  uint64_t tilesRead{}, cacheHits{}, peakWorkingBytes{}, validSamples{}, totalSamples{};
  double columnResolutionMetres{}, rowResolutionMetres{};
  uint32_t displayDetail{};
};

struct IfcTerrainPickUiState {
  std::string key, name;
  util::SitePoint projectMetres{}, siteMetres{};
  double rawElevation{};
  bool heightVerified{};
};

struct IfcSiteSectionSegmentUi {
  double fromStationMetres{}, toStationMetres{}, fromElevationMetres{}, toElevationMetres{};
  std::string occurrenceLabel;
};

struct IfcSiteSectionProfileUi {
  uint64_t revision{};
  double lengthMetres{};
  std::string terrainName, verticalReference, diagnostic;
  std::vector<IfcSiteSectionSegmentUi> terrain, ifc;
  bool terrainHeightQualified{}, ifcHeightsQualified{};
  util::SitePoint startProjectMetres{}, endProjectMetres{};
};

struct IfcSiteSectionProbeUi {
  double stationMetres{};
  util::SitePoint siteMetres{}, projectMetres{};
  std::string occurrenceLabel;
  std::optional<double> terrainElevationMetres, clearanceMetres;
  std::string verticalDiagnostic;
};

struct IfcSiteMapLayerUi {
  std::string key, name, diagnostic;
  util::SiteLayerKind kind{};
  util::SiteMapLayerSettings settings;
  bool available{};
  size_t featureCount{};
};

struct IfcSiteMapPickUi {
  util::SiteMapSelection selection;
  std::optional<util::SitePoint> projectMetres;
  std::optional<double> elevationMetres;
  bool elevationQualified{};
  std::string terrainStatus, imageryStatus;
  std::string terrainLayerName;
  std::string imageryName, featureName, featureLayer;
  bool regionalGeology{};
  std::optional<std::array<uint32_t, 2>> imagePixel;
  std::vector<std::pair<std::string, std::string>> attributes;
};

struct IfcSiteMapUiState {
  uint64_t textureId{};
  // West, south, east, north in site metres. Texture rows run north to south.
  std::optional<std::array<double, 4>> boundsMetres;
  std::vector<std::array<std::array<double, 2>, 4>> terrainOutlines;
  std::vector<IfcSiteMapLayerUi> layers;
  std::string diagnostic;
  std::optional<IfcSiteMapPickUi> pick;
};

struct IfcSurveyUiState {
  std::shared_ptr<const util::SurveyCloud> cloud;
  std::optional<util::SurveyRegistration> registration;
  std::optional<util::SurveyFit> fit;
  std::string sourceKey, registrationPath, bindingDiagnostic;
  bool bindingValid{}, canUndo{}, canRedo{};
  size_t displayedSamples{};
  std::optional<util::SitePoint> pickedTargetProjectMetres;
  std::shared_ptr<const util::SurveyDeviationResult> deviation;
  SurveyDeviationDisplay deviationDisplay{SurveyDeviationDisplay::Original};
  std::string deviationOccurrence;
  size_t deviationDisplayedPoints{};
  bool deviationBusy{};
};

struct IfcEarthworksTerrainUi {
  std::string key;
  // West, south, east and north limits of the sample-centre footprint.
  std::optional<std::array<double, 4>> eastNorthBoundsMetres;
};

struct IfcSiteGeologyLayerUi {
  std::string key;
  std::shared_ptr<const util::SiteGeologyData> data;
  std::string diagnostic;
};

struct IfcNeuralCaptureUi {
  std::string key;
  std::shared_ptr<const util::NeuralCaptureFit> fit;
  bool canFrame{};
  bool radianceField{};
  bool relightable{};
  std::string tileStatus;
};

struct IfcSourcesUiState {
  std::vector<IfcSourcesUiRow> rows;
  uint64_t documentGeneration{};
  std::string workspacePath;
  bool busy{};
  std::string diagnostic;
  bool diagnosticIsError{};
  std::shared_ptr<const util::SiteWorkspace> site;
  std::optional<util::SitePoint> pickedProjectMetres;
  std::vector<std::optional<util::SiteResidual>> siteCheckResiduals;
  std::vector<std::string> siteLayerDiagnostics;
  std::vector<IfcNeuralCaptureUi> neuralCaptures;
  std::string neuralCameraLayer, neuralCameraName, neuralRenderDiagnostic;
  std::vector<IfcTerrainLayerUiState> terrainLayers;
  std::optional<IfcTerrainPickUiState> terrainPick;
  std::shared_ptr<const IfcSiteSectionProfileUi> siteSectionProfile;
  std::optional<IfcSiteSectionProbeUi> siteSectionProbe;
  std::shared_ptr<const util::SurveySectionResult> siteSectionSurvey;
  uint64_t siteSectionSurveyRevision{};
  bool siteSectionSurveyBusy{};
  std::string siteSectionSurveyDiagnostic;
  std::vector<IfcSiteGeologyLayerUi> siteSectionGeologyLayers;
  std::shared_ptr<const util::SiteSectionGeologyResult> siteSectionGeology;
  bool siteSectionGeologyBusy{};
  std::string siteSectionGeologyDiagnostic;
  std::optional<util::SitePoint> siteSectionPickedProjectMetres;
  IfcSiteMapUiState siteMap;
  IfcSurveyUiState survey;
  std::vector<IfcEarthworksTerrainUi> earthworksTerrainLayers;
  std::shared_ptr<const geometry::TerrainEarthworksResult> earthworks;
  std::string earthworksExistingLayerKey, earthworksProposedLayerKey, earthworksDiagnostic;
  uint64_t earthworksRevision{};
  bool earthworksBusy{}, earthworksDiagnosticIsError{};
};

enum class BimFloorPlanElevationMode : uint32_t {
  ProjectedGround = 0,
  SourceElevation = 1,
};

struct BimFloorPlanOverlayState {
  bool enabled{false};
  bool depthTest{false};
  BimFloorPlanElevationMode elevationMode{
      BimFloorPlanElevationMode::ProjectedGround};
  glm::vec3 color{0.02f, 0.02f, 0.02f};
  float opacity{0.85f};
  float lineWidth{1.0f};
};

enum class BimElevationTechnicalStyle : uint32_t {
  Shaded = 0,
  ShadedWithLines = 1,
  HiddenLine = 2,
};

struct BimElevationViewState {
  CameraViewPreset preset{CameraViewPreset::Front};
  // Display intent is mapped onto the existing G-buffer and wireframe controls.
  BimElevationTechnicalStyle style{BimElevationTechnicalStyle::ShadedWithLines};
  bool forceOrthographic{true};
  bool useDepthTestedLines{true};
  bool syncSectionPlaneToView{false};
};

struct BimElevationViewRequest {
  CameraViewPreset preset{CameraViewPreset::Front};
  BimElevationTechnicalStyle style{BimElevationTechnicalStyle::ShadedWithLines};
  bool forceOrthographic{true};
  bool useDepthTestedLines{true};
  bool syncSectionPlaneToView{false};
};

struct BimDrawingExportUiState {
  std::string path{"bim-drawing.svg"};
  container::renderer::BimDrawingExportMode mode{
      container::renderer::BimDrawingExportMode::Plan};
  float paperWidthMm{297.0f};
  float paperHeightMm{210.0f};
  float modelUnitsPerPaperMm{50.0f};
  float scaleDenominator{50.0f};
  bool usePrintScaleForPlan{false};
  bool exportRequested{false};
};

enum class BimMeasurementSnapMode : uint32_t {
  Off = 0,
  Vertex = 1,
  Edge = 2,
  Face = 3,
  Bounds = 4,
  Floor = 5,
};

struct BimMeasurementSnapUiState {
  BimMeasurementSnapMode mode{BimMeasurementSnapMode::Off};
  float maxScreenDistancePixels{12.0f};
};

struct BimMeasurementCapturedPoint {
  glm::vec3 center{0.0f};
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
  std::string label{};
  std::string modelPath{};
  container::renderer::BimSnapKind snapKind{};
};

struct BimInspectionState;

[[nodiscard]] std::optional<BimMeasurementCapturedPoint>
CaptureBimMeasurementPointFromSelection(
    const BimInspectionState &inspection,
    const BimMeasurementSnapUiState &snapState);

struct BimLayerVisibilityState {
  bool pointCloudVisible{true};
  bool curvesVisible{true};
  bool spaceLayerVisible{false};
  bool xrayLayerVisible{false};
  bool clashLayerVisible{false};
  bool markupLayerVisible{false};
};

struct BimHardClashElementRef {
  std::string guid;
  std::string sourceId;
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
};

struct BimHardClashGroup {
  // A category by exact name, or the saved set's members at the time of Run.
  std::variant<std::string, std::vector<BimHardClashElementRef>> members;
};

struct BimHardClashRunRequest {
  BimHardClashGroup first;
  BimHardClashGroup second;
  std::optional<double> minimumClearanceMeters;
};

using CoordinationChecks = std::vector<util::BimCoordinationCheck>;
struct BimCoordinationCommand {
  enum class Action { Create, Rename, Duplicate, Delete, Run, Frame, Review, Topic, Report };
  Action action{};
  std::shared_ptr<const CoordinationChecks> expected;
  std::string id, name, note, path;
  std::optional<BimHardClashRunRequest> groups;
  size_t finding{};
  util::BimCoordinationDisposition disposition{};
};

struct BimHardClashResultRow {
  uint32_t firstObjectIndex{}, secondObjectIndex{};
  std::string firstId, secondId;
  double overlapM3{};
  std::optional<double> clearanceMeters;
  std::string clearanceRelation;
};

struct BimHardClashSkippedRow {
  std::string id, reason;
};

struct BimHardClashUiState {
  bool running{}, pairLimitReached{};
  std::string status;
  size_t scannedPairs{}, invalidElements{}, failedPairs{};
  std::vector<BimHardClashResultRow> rows;
  std::vector<BimHardClashSkippedRow> skipped;
  std::optional<double> minimumClearanceMeters;
};

struct BimHardClashSaveViewpointRequest {
  size_t rowIndex{};
  std::string path;
};

struct BimSunHoursUiState {
  bool running{};
  std::string status;
  std::shared_ptr<const container::renderer::BimSunHoursResult> result;
};

struct BimLodStreamingUiState {
  bool autoLod{true};
  bool drawBudgetEnabled{false};
  int drawBudgetMaxObjects{10000};
  int lodBias{0};
  float screenErrorPixels{2.0f};
  bool pauseStreamingRequest{false};
  bool keepVisibleStoreysResident{false};
};

struct SectionPlaneState {
  bool enabled{false};
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
  float offset{0.0f};
  bool visualPlaneVisible{true};
  bool visualPlaneEditable{false};
  float visualPlaneSize{10.0f};
  glm::vec3 visualPlaneColor{0.12f, 0.62f, 1.0f};
  float visualPlaneOpacity{0.55f};
  float visualPlaneLineWidth{2.0f};
};

struct BimBoxClipUiState {
  bool enabled{false};
  bool invert{false};
  glm::vec3 min{-10.0f, -10.0f, -10.0f};
  glm::vec3 max{10.0f, 10.0f, 10.0f};
};

struct BimClipCapHatchingUiState {
  bool capPreview{false};
  bool hatchingPreview{false};
  glm::vec3 capColor{0.06f, 0.08f, 0.10f};
  float capOpacity{0.82f};
  float hatchSpacing{0.25f};
  float hatchAngleDegrees{45.0f};
  float hatchLineWidth{1.0f};
  glm::vec3 hatchColor{0.08f, 0.08f, 0.08f};
  bool perMaterialCutStyles{false};
  uint32_t concreteMaterialIndex{0};
  float concreteHatchSpacing{0.12f};
  uint32_t glassMaterialIndex{1};
  float glassHatchSpacing{0.75f};
  bool sectionMarkersPreview{true};
  glm::vec3 sectionMarkerColor{0.95f, 0.62f, 0.12f};
  float sectionMarkerLineWidth{2.0f};
};

struct BimInspectionState {
  bool hasScene{false};
  const void *metadataSource{nullptr};
  uint64_t metadataRevision{0};
  std::string modelPath{};
  std::span<const container::util::ContentFingerprint> modelSourceFingerprints{};
  container::renderer::BimElementBounds sunHoursModelBounds{};
  container::renderer::BimMetadataTableView elements{};
  const container::renderer::BimSpatialHierarchy *spatialHierarchy{};
  std::function<void(uint32_t)> selectObject{};
  std::function<void(uint32_t)> focusObject{};
  const container::geometry::ImportReport *importReport{nullptr};
  size_t objectCount{0};
  size_t meshObjectCount{0};
  size_t pointObjectCount{0};
  size_t curveObjectCount{0};
  size_t opaqueDrawCount{0};
  size_t transparentDrawCount{0};
  size_t pointOpaqueDrawCount{0};
  size_t pointTransparentDrawCount{0};
  size_t curveOpaqueDrawCount{0};
  size_t curveTransparentDrawCount{0};
  size_t nativePointOpaqueDrawCount{0};
  size_t nativePointTransparentDrawCount{0};
  size_t nativeCurveOpaqueDrawCount{0};
  size_t nativeCurveTransparentDrawCount{0};
  size_t meshletClusterCount{0};
  size_t meshletSourceClusterCount{0};
  size_t meshletEstimatedClusterCount{0};
  size_t meshletObjectReferenceCount{0};
  size_t meshletGpuResidentObjectCount{0};
  size_t meshletGpuResidentClusterCount{0};
  size_t meshletGpuBufferBytes{0};
  bool meshletGpuComputeReady{false};
  bool meshletGpuDispatchPending{false};
  uint32_t meshletMaxLodLevel{0};
  bool optimizedModelMetadataCacheable{false};
  bool optimizedModelMetadataCacheHit{false};
  bool optimizedModelMetadataCacheStale{false};
  bool optimizedModelMetadataCacheWritten{false};
  std::string optimizedModelMetadataCacheKey{};
  std::string optimizedModelMetadataCachePath{};
  std::string optimizedModelMetadataCacheStatus{};
  size_t drawBudgetVisibleObjectCount{0};
  size_t drawBudgetVisibleMeshObjectCount{0};
  size_t drawBudgetVisibleMeshletClusterCount{0};
  uint32_t drawBudgetVisibleMaxLodLevel{0};
  size_t floorPlanDrawCount{0};
  std::function<bool(BimFloorPlanElevationMode)> hasFloorPlanLineworkForView;
  size_t uniqueTypeCount{0};
  size_t uniqueStoreyCount{0};
  size_t uniqueMaterialCount{0};
  size_t uniqueDisciplineCount{0};
  size_t uniquePhaseCount{0};
  size_t uniqueFireRatingCount{0};
  size_t uniqueLoadBearingCount{0};
  size_t uniqueStatusCount{0};
  bool hasSourceUnits{false};
  std::string sourceUnits{};
  bool hasMetersPerUnit{false};
  float metersPerUnit{1.0f};
  bool hasImportScale{false};
  float importScale{1.0f};
  bool hasEffectiveImportScale{false};
  float effectiveImportScale{1.0f};
  bool hasSourceUpAxis{false};
  std::string sourceUpAxis{};
  bool hasCoordinateOffset{false};
  glm::dvec3 coordinateOffset{0.0};
  std::string coordinateOffsetSource{};
  std::string crsName{};
  std::string crsAuthority{};
  std::string crsCode{};
  std::string mapConversionName{};
  std::span<const container::renderer::BimScheduleRow>
      scheduleByClassAndStoreyRows{};
  std::span<const container::renderer::BimScheduleRow>
      scheduleByTypeAndStoreyRows{};
  std::span<const container::renderer::BimScheduleRow>
      scheduleByMaterialRows{};
  bool hasSelectedCoordinateReadout{false};
  container::renderer::BimCoordinateReadout selectedCoordinateReadout{};
  bool hasOriginRebaseRecommendation{false};
  container::renderer::BimOriginRebaseRecommendation
      originRebaseRecommendation{};
  std::span<const std::string> elementTypes{};
  std::span<const std::string> elementStoreys{};
  std::span<const std::string> elementMaterials{};
  std::span<const std::string> elementDisciplines{};
  std::span<const std::string> elementPhases{};
  std::span<const std::string> elementFireRatings{};
  std::span<const std::string> elementLoadBearingValues{};
  std::span<const std::string> elementStatuses{};
  std::span<const container::renderer::BimStoreyRange> elementStoreyRanges{};
  const container::renderer::BimRelationshipGraph *relationshipGraph{nullptr};

  bool hasSelection{false};
  uint32_t selectedObjectIndex{0};
  uint32_t sourceElementIndex{0};
  uint32_t meshId{0};
  uint32_t sourceMaterialIndex{0};
  uint32_t materialIndex{0};
  uint32_t semanticTypeId{0};
  glm::vec4 sourceColor{0.8f, 0.82f, 0.86f, 1.0f};
  std::string guid{};
  std::string type{};
  std::string displayName{};
  std::string objectType{};
  std::string storeyName{};
  std::string storeyId{};
  std::string materialName{};
  std::string materialCategory{};
  std::string discipline{};
  std::string phase{};
  std::string fireRating{};
  std::string loadBearing{};
  std::string status{};
  std::string sourceId{};
  std::string geometryKind{};
  std::string serviceRouteGeometry{};
  std::span<const container::renderer::BimElementProperty> properties{};
  bool transparent{false};
  bool doubleSided{false};
  bool hasSelectionBounds{false};
  glm::vec3 selectionBoundsMin{0.0f};
  glm::vec3 selectionBoundsMax{0.0f};
  glm::vec3 selectionBoundsCenter{0.0f};
  glm::vec3 selectionBoundsSize{0.0f};
  float selectionBoundsRadius{0.0f};
  float selectionFloorElevation{0.0f};
  bool federated{};
  std::string_view federationWorkspaceKey;
};

struct ViewpointBimComponent {
  std::string guid;
  std::string sourceId;
};

struct ViewpointCameraBasis {
  glm::vec3 direction{0.0f, 0.0f, -1.0f};
  glm::vec3 up{0.0f, 1.0f, 0.0f};
};

struct ViewpointClipRange {
  float nearPlane{};
  float farPlane{};
  bool infiniteFar{};
};

struct ViewpointProjectionState {
  bool orthographic{false};
  float verticalFieldOfViewDegrees{60.0f};
  float orthographicViewHeight{10.0f};
  float aspectRatio{1.0f};
  std::optional<ViewpointClipRange> clipRange{};
  bool fixedAspect{};
};

struct ViewpointComponentVisibility {
  bool defaultVisibility{true};
  std::vector<ViewpointBimComponent> exceptions{};
};

struct ViewpointPresentationState {
  SectionPlaneState sectionPlane{};
  BimBoxClipUiState boxClip{};
  BimFloorPlanOverlayState floorPlan{};
  std::optional<container::renderer::BimServiceRouteOverlaySettings> serviceRoutes{};
  BimClipCapHatchingUiState clipCapHatching{};
  BimLayerVisibilityState layers{};
  std::optional<ViewpointComponentVisibility> componentVisibility{};
};

struct ViewpointSnapshotState {
  std::string label{};
  TransformControls camera{};
  std::optional<ViewpointProjectionState> projection{};
  std::optional<ViewpointCameraBasis> cameraBasis{};
  uint32_t selectedMeshNode{std::numeric_limits<uint32_t>::max()};
  uint32_t selectedBimObjectIndex{std::numeric_limits<uint32_t>::max()};
  std::string selectedBimGuid{};
  std::string selectedBimType{};
  std::string selectedBimSourceId{};
  std::vector<ViewpointBimComponent> additionalBimSelections{};
  std::string bimModelPath{};
  BimFilterState bimFilter{};
  BimPhaseTimelineUiState phaseTimeline{};
  std::vector<container::util::ContentFingerprint> bimModelSourceFingerprints{};
  std::optional<ViewpointPresentationState> presentation{};
  // Inward planes in the camera's render axes and coordinate units. An empty
  // list explicitly clears clipping. Legacy snapshots may omit the field.
  std::optional<std::vector<glm::dvec4>> clippingPlanes{};
  std::optional<ViewpointComponentVisibility> visibility{};
  double metresPerRendererUnit{1.0};
  // A standard BCF with no editor sidecar has already been rotated into the
  // renderer's axes but uses metres until it is bound to the loaded BIM model.
  bool standardMetricCoordinates{false};
};

[[nodiscard]] bool viewpointModelMismatch(
    const ViewpointSnapshotState &snapshot, std::string_view currentPath,
    std::span<const container::util::ContentFingerprint> currentFingerprints);

struct SceneHierarchyParentCandidateRow {
  std::optional<uint32_t> parent{};
  std::string label{};
  bool selected{false};
};

struct SceneHierarchyParentCandidateCacheState {
  const container::scene::SceneGraph *source{nullptr};
  uint64_t identity{0};
  uint64_t revision{std::numeric_limits<uint64_t>::max()};
  size_t nodeCount{0};
  size_t rootCount{0};
  uint32_t nodeIndex{std::numeric_limits<uint32_t>::max()};
  uint32_t currentParent{std::numeric_limits<uint32_t>::max()};
  bool popupOpen{false};
  std::optional<size_t> selectedRow{};
  std::vector<SceneHierarchyParentCandidateRow> rows{};
};

struct SceneHierarchyRowPopupState {
  uint64_t graphIdentity{};
  uint64_t nodeIncarnation{};
  uint32_t nodeIndex{};
  uint32_t popupId{};
};

struct SceneHierarchyUiStatistics {
  size_t visibleRows{0};
  size_t submittedRows{0};
  uint64_t cacheRebuilds{0};
  // Conservative retained-capacity estimate, including cached label storage.
  size_t cachedBytes{0};
};

struct GuiPanelBounds {
  glm::vec2 position{};
  glm::vec2 size{};
};

struct GuiWorkspaceLayout {
  GuiPanelBounds center{};
  GuiPanelBounds sensor{};
  GuiPanelBounds replay{};
};

[[nodiscard]] GuiWorkspaceLayout buildGuiWorkspaceLayout(
    glm::vec2 workPosition, glm::vec2 workSize, float scale,
    bool showSensors, bool showReplay);

// Keeps restored/resized floating panels inside the current viewport, even
// after switching from a large monitor to a smaller render window.
[[nodiscard]] GuiPanelBounds constrainGuiPanelToWorkArea(
    glm::vec2 workPosition, glm::vec2 workSize, GuiPanelBounds panel);

struct SampleModelOption {
  std::string label{};
  std::string path{};
};

enum class RenderSetupAction {
  Capture,
  Update,
  Activate,
  Deactivate,
  Rename,
  Delete,
  Open,
  Save,
};

struct RenderSetupRequest {
  RenderSetupAction action{};
  std::string name;
  std::string newName;
  std::string path;
};

struct RenderSetupUiState {
  bool available{};
  std::vector<std::string> names;
  std::string activeName;
  std::string status;
  std::string path;
  std::optional<container::renderer::DisplayGrade> previewGrade;
};

// Reusable CPU ImGui widget: call inside an active window/popup. The returned
// index always refers to the original catalog, even after filtering/clipping.
[[nodiscard]] std::optional<size_t> drawSampleModelList(
    std::span<const SampleModelOption> models, std::string &filter,
    int selectedIndex, bool gltfOnly = false);

[[nodiscard]] bool isGltfMergePath(std::string_view path);

class GuiManager : public container::renderer::RenderOverlay {
public:
  enum class EditHistoryRequest { None, Undo, Redo };
  struct MaterialVariantControls {
    std::vector<std::string> names;
    int selected{-1};
    std::optional<int> requested;
    std::string error;
  };
  [[nodiscard]] MaterialVariantControls& materialVariantControls() { return materialVariantControls_; }
  [[nodiscard]] MaterialVariantControls& gltfSceneControls() { return gltfSceneControls_; }
  [[nodiscard]] GltfAnimationControls& gltfAnimationControls() { return gltfAnimationControls_; }
  [[nodiscard]] const GltfAnimationControls& gltfAnimationControls() const { return gltfAnimationControls_; }
  void setEditHistoryState(bool canUndo, bool canRedo, std::string undoLabel,
                          std::string redoLabel) {
    canUndoEdit_ = canUndo;
    canRedoEdit_ = canRedo;
    undoEditLabel_ = std::move(undoLabel);
    redoEditLabel_ = std::move(redoLabel);
  }
  [[nodiscard]] EditHistoryRequest consumeEditHistoryRequest() {
    return std::exchange(editHistoryRequest_, EditHistoryRequest::None);
  }
  [[nodiscard]] EditorHistoryRoute editorHistoryRoute() const noexcept { return editorHistory_; }
  [[nodiscard]] std::optional<std::string> consumeSceneSaveRequest() {
    return std::exchange(sceneSaveRequest_, std::nullopt);
  }
  [[nodiscard]] std::optional<std::string> consumeLinkedSceneSaveRequest() {
    return std::exchange(linkedSceneSaveRequest_, std::nullopt);
  }
  void setReviewProjectUiState(ReviewProjectUiState state);
  [[nodiscard]] ReviewSceneObjectControls& reviewSceneObjectControls() noexcept { return reviewSceneObjectControls_; }
  [[nodiscard]] bool requestMatchingRelink(std::string sourceKey, std::string path, bool confirm) {
    if (reviewProjectRequest_ || reviewProjectUiState_.busy) return false;
    const auto& pending = reviewProjectUiState_.pendingRelink;
    if (confirm && (!pending || pending->match != ReviewProjectRelinkMatch::Identical ||
                    pending->sourceKey != sourceKey || pending->replacementPath != path))
      return false;
    reviewProjectRequest_ = ReviewProjectRequest{confirm ? ReviewProjectCommand::ConfirmRelink
                                                         : ReviewProjectCommand::InspectRelink,
                                                std::move(path), std::move(sourceKey)};
    return true;
  }
  [[nodiscard]] std::optional<ReviewProjectRequest> consumeReviewProjectRequest() {
    return std::exchange(reviewProjectRequest_, std::nullopt);
  }
  [[nodiscard]] std::optional<ReviewHandoffRequest> consumeReviewHandoffRequest() {
    return std::exchange(reviewHandoffRequest_, std::nullopt);
  }
  void setReviewInspectionUiState(ReviewInspectionUiState state);
  [[nodiscard]] std::optional<ReviewInspectionRequest> consumeReviewInspectionRequest() {
    return std::exchange(reviewInspectionRequest_, std::nullopt);
  }
  [[nodiscard]] bool reviewInspectionSheetVisible() const { return reviewInspectionVisible_; }
  void openReviewInspectionSheet(std::optional<uint32_t> measurementId = {});
  void drawReviewInspectionSheet(const GuiPanelBounds &workArea);
  void setReviewRecoveryUiState(ReviewRecoveryUiState state);
  [[nodiscard]] bool requestCheckpointRecovery(const std::string& id, const std::string& manualProject) {
    if (reviewRecoveryRequest_ || reviewRecoveryUiState_.busy || reviewRecoveryUiState_.dirty ||
        reviewRecoveryUiState_.nativeSceneDirty)
      return false;
    for (const auto& candidate : reviewRecoveryUiState_.candidates) {
      if (candidate.id == id && !candidate.unavailable && candidate.projectPath == manualProject) {
        reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Recover, id};
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] std::optional<ReviewRecoveryRequest> consumeReviewRecoveryRequest() {
    return std::exchange(reviewRecoveryRequest_, std::nullopt);
  }
  void setRenderSetupState(RenderSetupUiState state);
  [[nodiscard]] std::optional<RenderSetupRequest> consumeRenderSetupRequest() {
    return std::exchange(renderSetupRequest_, std::nullopt);
  }
  void drawRenderSetupControls();
  void setLinkedSceneSaveAvailable(bool available) noexcept { linkedSceneSaveAvailable_ = available; }
  void setLinkedNodeAuthoringQueries(std::function<bool(uint32_t)> readOnly,
                                    std::function<bool(uint32_t)> canMakeEditable) {
    linkedNodeReadOnly_ = std::move(readOnly);
    canMakeLinkedNodeEditable_ = std::move(canMakeEditable);
  }
  void acceptSceneSave(std::string path) {
    savedScenePath_ = std::move(path);
    sceneSavePathInput_ = savedScenePath_;
    statusMessage_ = "Saved primary scene: " + savedScenePath_;
  }
  [[nodiscard]] std::optional<uint64_t> sceneEditGesture() const {
    return sceneEditGesture_;
  }
  [[nodiscard]] bool sceneEditGestureActive() const {
    return sceneEditGestureActive_ || lightEditControls_.gestureActive();
  }
  GuiManager();
  ~GuiManager() override;

  void initialize(VkInstance instance, VkDevice device,
                  VkPhysicalDevice physicalDevice, VkQueue graphicsQueue,
                  uint32_t graphicsQueueFamily, RenderingPassHandle renderPass,
                  uint32_t imageCount, GLFWwindow *window,
                  const std::string &defaultModelPath,
                  float defaultImportScale,
                  const std::filesystem::path &editorLayoutPath = {});

  void shutdown(VkDevice device);
  // Call after retiring the GUI's GPU work and any app texture descriptors
  // when the swapchain image count changes.
  void updateSwapchainRendering(RenderingPassHandle renderPass,
                                uint32_t imageCount);
  [[nodiscard]] uint32_t swapchainImageCount() const { return swapchainImageCount_; }
  [[nodiscard]] uint64_t swapchainRenderingGeneration() const {
    return swapchainRenderingGeneration_;
  }
  void setMsaaSampleState(std::span<const uint32_t> options,
                          uint32_t activeSamples);
  [[nodiscard]] std::optional<uint32_t> consumeMsaaSampleChange();
  void setRenderEngineOptions(
      std::vector<RenderEngineOption> options,
      container::renderer::RenderTechniqueId active);
  [[nodiscard]] std::optional<container::renderer::RenderTechniqueId>
  consumeRenderEngineChange();
  void setNativeRayPipelineCompiling(bool compiling) { nativeRayPipelineCompiling_ = compiling; }
  void setGaussianSplatFilterState(bool available, container::renderer::GaussianSplatFootprintFilter filter) {
    gaussianSplatsAvailable_ = available;
    gaussianSplatFilter_ = filter;
  }
  [[nodiscard]] container::renderer::GaussianSplatFootprintFilter gaussianSplatFilter() const {
    return gaussianSplatFilter_;
  }
  void setReferencePathStatus(std::string status) { referencePathStatus_ = std::move(status); }
  void setReferencePathDisplay(container::renderer::ReferencePathDisplayMode mode) { referencePathDisplay_ = mode; }
  [[nodiscard]] container::renderer::ReferencePathDisplayMode referencePathDisplay() const { return referencePathDisplay_; }
  void setReferenceRestirMode(container::renderer::ReferenceRestirMode mode) { referenceRestirMode_ = mode; }
  [[nodiscard]] container::renderer::ReferenceRestirMode referenceRestirMode() const { return referenceRestirMode_; }
  void setReferencePathLens(container::renderer::ReferencePathLensSettings lens) { referencePathLens_ = lens; }
  [[nodiscard]] const container::renderer::ReferencePathLensSettings& referencePathLens() const { return referencePathLens_; }
  void setReferenceFireflyClamp(float clamp) { referenceFireflyClamp_ = clamp; }
  [[nodiscard]] float referenceFireflyClamp() const { return referenceFireflyClamp_; }
  [[nodiscard]] bool consumeReferenceAutofocusRequest();
  void setReferenceGround(container::renderer::ReferenceGroundSettings ground) { referenceGround_ = ground; }
  [[nodiscard]] const container::renderer::ReferenceGroundSettings& referenceGround() const { return referenceGround_; }
  void setReferenceOidn(container::renderer::ReferenceOidnSettings settings) { referenceOidn_ = settings; }
  [[nodiscard]] container::renderer::ReferenceOidnSettings referenceOidn() const { return referenceOidn_; }
  [[nodiscard]] container::renderer::RenderTechniqueId activeRenderEngine()
      const;
  void setRenderTechniqueDebugState(GuiRenderTechniqueDebugState state);
  void setPhysicsPanelState(PhysicsPanelState state);
  [[nodiscard]] const GuiRenderTechniqueDebugState &
  renderTechniqueDebugState() const;
  [[nodiscard]] std::optional<ModelLoadRequest> consumeModelLoadRequest();
  // Shared by widgets and deterministic captures; consumed before NewFrame.
  void queueModelLoadRequest(std::string path, float importScale,
                             std::string label,
                             std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions = {});
  // Validates before replacing any queued operation. Shared by the import
  // dialog and deterministic captures; source I/O stays on the serial worker.
  void queueModelMergeRequest(std::string path,
      std::string parentName = "Imported scene",
      std::optional<int> incomingScene = std::nullopt,
      const glm::mat4& placementMatrix = glm::mat4(1.0f),
      std::optional<std::array<double, 16>> authoredPlacement = {});
  void queueModelUnloadRequest();
  // Only call once a model replacement/unload has succeeded.
  void resetModelInspectionState();
  [[nodiscard]] bool queueSampleModelLoadRequest(std::string_view label);

  void startFrame();
  [[nodiscard]] bool frameOpen() const noexcept { return imguiFrameOpen_; }
  void endFrame() override;
  void render(VkCommandBuffer commandBuffer) override;
  [[nodiscard]] bool consumeShaderReloadRequest() {
    return std::exchange(shaderReloadRequested_, false);
  }
  void setGpuHierarchyTransforms(bool enabled) { gpuHierarchyTransforms_ = enabled; }
  [[nodiscard]] bool gpuHierarchyTransforms() const { return gpuHierarchyTransforms_; }
  struct ImageExportRequest {
    std::string path;
    bool viewportOnly{};
  };
  [[nodiscard]] ImageExportRequest consumeImageExportRequest() {
    return std::exchange(imageExportRequest_, {});
  }
  // Safe while scene resources are being replaced: uses only ImGui state.
  void drawModelLoadingProgress(std::string_view label, bool unloading,
                                std::string_view stage);

  void drawViewportInteractionControls(
      const ViewportInteractionState &state,
      const std::function<void(ViewportTool)> &setTool,
      const std::function<void(TransformSpace)> &setTransformSpace,
      const std::function<void(TransformAxis)> &setTransformAxis,
      const std::function<void(ViewportNavigationStyle)> &setNavigationStyle,
      const std::function<void(bool)> &setTransformSnapEnabled);
  void setComponentAlignmentUiState(ComponentAlignmentUiState state);
  [[nodiscard]] std::optional<ComponentAlignmentRequest> consumeComponentAlignmentRequest() {
    return std::exchange(componentAlignmentRequest_, std::nullopt);
  }
  void openComponentAlignment();
  [[nodiscard]] bool componentAlignmentVisible() const { return componentAlignmentVisible_; }
  [[nodiscard]] bool componentAlignmentOwnsViewport() const {
    return componentAlignmentState_.picking != ComponentAlignmentTarget::None;
  }
  void drawComponentAlignmentOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection) const;
  void drawIfcSiteSectionOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection) const;
  void drawIfcSiteMapOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection) const;
  [[nodiscard]] std::optional<glm::dvec4> ifcSiteMapPanelFramebufferBounds(glm::dvec2 extent) const;
  void drawSurveyRegistrationOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection) const;
  void setExplodedAssemblyUiState(ExplodedAssemblyUiState state);
  [[nodiscard]] std::optional<ExplodedAssemblyRequest> consumeExplodedAssemblyRequest() {
    return std::exchange(explodedAssemblyRequest_, std::nullopt);
  }
  void openExplodedAssembly();
  [[nodiscard]] bool explodedAssemblyVisible() const { return explodedAssemblyVisible_; }
  void setAssemblyPartsUiState(AssemblyPartsUiState state);
  [[nodiscard]] std::optional<AssemblyPartsRequest> consumeAssemblyPartsRequest() {
    return std::exchange(assemblyPartsRequest_, std::nullopt);
  }
  void openAssemblyParts();
  [[nodiscard]] bool assemblyPartsVisible() const { return assemblyPartsVisible_; }
  [[nodiscard]] bool assemblyPartsShowCallouts() const { return assemblyPartsUiState_.showCallouts; }
  void drawAssemblyPartsOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection,
                                std::span<const AssemblyPartsOverlayOccurrence> occurrences) const;
  [[nodiscard]] bool cameraPlacementVisible() const { return cameraPlacementVisible_; }
  [[nodiscard]] std::optional<CameraPlacementUiAction> drawCameraPlacementWindow(
      const GuiPanelBounds &workArea, const CameraPlacementUiState &state);
  void openPhotoRegistration();
  [[nodiscard]] bool photoRegistrationVisible() const { return photoRegistrationVisible_; }
  [[nodiscard]] std::optional<PhotoRegistrationUiAction> drawPhotoRegistrationWindow(
      const GuiPanelBounds &workArea, const PhotoRegistrationUiState &state);
  void drawPhotoRegistrationViewportOverlay(
      const GuiPanelBounds &bounds, const PhotoRegistrationUiState &state) const;
  void setDatasetRecipeVisible(bool visible) {
    datasetRecipeVisible_ = visible;
    datasetRecipeFocusRequested_ = visible;
  }
  [[nodiscard]] bool datasetRecipeVisible() const { return datasetRecipeVisible_; }
  void setDatasetRecipeState(DatasetRecipeState state) { datasetRecipeState_ = std::move(state); }
  [[nodiscard]] const DatasetRecipeState& datasetRecipeState() const { return datasetRecipeState_; }
  void submitDatasetRecipeRequest(DatasetRecipeRequest request) { datasetRecipeRequest_ = std::move(request); }
  [[nodiscard]] std::optional<DatasetRecipeRequest> consumeDatasetRecipeRequest() {
    return std::exchange(datasetRecipeRequest_, std::nullopt);
  }
  void drawDatasetRecipePanel();
  void setCaptureJobsVisible(bool visible) { captureJobsVisible_ = visible; captureJobsFocus_ = visible; }
  void setDatasetReviewVisible(bool visible) { datasetReviewVisible_ = visible; datasetReviewFocus_ = visible; }
  [[nodiscard]] bool captureJobsVisible() const { return captureJobsVisible_; }
  [[nodiscard]] bool datasetReviewVisible() const { return datasetReviewVisible_; }
  void setDatasetCaptureState(DatasetCaptureState state) { datasetCaptureState_ = std::move(state); }
  [[nodiscard]] const DatasetCaptureState& datasetCaptureState() const { return datasetCaptureState_; }
  void submitDatasetCaptureRequest(DatasetCaptureRequest request) { datasetCaptureRequests_.push_back(std::move(request)); }
  [[nodiscard]] std::vector<DatasetCaptureRequest> consumeDatasetCaptureRequests() {
    return std::exchange(datasetCaptureRequests_, {});
  }
  void drawDatasetCapturePanels();
  void setVideoPlayerView(VideoPlayerView view) { videoPlayer_.setView(std::move(view)); }
  [[nodiscard]] bool videoPlayerVisible() const noexcept { return videoPlayer_.visible(); }
  [[nodiscard]] std::optional<VideoPlayerRequest> consumeVideoPlayerRequest() { return videoPlayer_.consumeRequest(); }
  void drawVideoPlayer() { videoPlayer_.draw(); }
  [[nodiscard]] bool videoExportVisible() const noexcept { return videoExportVisible_; }
  bool consumeVideoExportFocus() { return std::exchange(videoExportFocus_, false); }
  void setVideoExportVisible(bool visible) { videoExportVisible_ = visible; videoExportFocus_ = visible; }
  [[nodiscard]] bool liveCamerasVisible() const noexcept { return liveCamerasVisible_; }
  bool consumeLiveCamerasFocus() { return std::exchange(liveCamerasFocus_, false); }
  void setLiveCamerasVisible(bool visible) { liveCamerasVisible_ = visible; liveCamerasFocus_ = visible; }
  void openA2uiReplay(const std::filesystem::path& path);
  using GpuTimingTool = std::function<nlohmann::json(std::string_view, const nlohmann::json&)>;
  void setGpuTimingToolHandler(GpuTimingTool handler) { gpuTimingTool_ = std::move(handler); }
  using AssistantLightEditTool = std::function<assistant::LightIntensityView(const assistant::LightIntensityAction&)>;
  void setAssistantLightEditHandler(AssistantLightEditTool handler) { assistantLightEditTool_ = std::move(handler); }
  using ReviewInspectionEvidenceQuery = std::function<const ReviewInspectionEvidenceResults&(ReviewInspectionEvidenceScope)>;
  using ReviewInspectionEvidenceDetailQuery = std::function<ReviewInspectionEvidenceDetail(uint32_t)>;
  void setReviewInspectionEvidenceQueries(ReviewInspectionEvidenceQuery results, ReviewInspectionEvidenceDetailQuery detail) {
    reviewInspectionEvidenceQuery_ = std::move(results);
    reviewInspectionEvidenceDetailQuery_ = std::move(detail);
  }
  [[nodiscard]] std::optional<ReviewInspectionEvidenceRequest> consumeReviewInspectionEvidenceRequest() {
    return std::exchange(reviewInspectionEvidenceRequest_, std::nullopt);
  }
  void drawReviewInspectionEvidence();
  [[nodiscard]] bool assistantSurfacesVisible() const noexcept { return assistantSurfacesVisible_; }
  void drawAssistantSurfacesPanel();
  void setBimEquipmentVisible(bool visible) { bimEquipmentVisible_ = visible; bimEquipmentFocus_ = visible; }
  [[nodiscard]] bool bimEquipmentVisible() const { return bimEquipmentVisible_; }
  void setBimEquipmentState(BimEquipmentState state) { bimEquipmentState_ = std::move(state); }
  [[nodiscard]] const BimEquipmentState& bimEquipmentState() const { return bimEquipmentState_; }
  void submitBimEquipmentRequest(BimEquipmentRequest request) { bimEquipmentRequests_.push_back(std::move(request)); }
  [[nodiscard]] std::vector<BimEquipmentRequest> consumeBimEquipmentRequests() {
    return std::exchange(bimEquipmentRequests_, {});
  }
  void drawBimEquipmentPanel();
  [[nodiscard]] container::renderer::MeasurementSnapKind measureSnapMode() const;
  [[nodiscard]] float measureSnapRadiusPixels() const;
  [[nodiscard]] bool measurementSelectsSurfaces() const;
  [[nodiscard]] const SurfaceSelectionControls &surfaceSelectionControls() const;
  [[nodiscard]] std::optional<SurfaceSelectionAction> consumeSurfaceSelectionAction();
  [[nodiscard]] std::optional<SurfaceMeasurementAnnotationRequest> consumeSurfaceAnnotationRequest();
  [[nodiscard]] std::optional<uint32_t> consumeSurfaceAnnotationSelectionRequest();
  void cancelSurfaceAnnotationRebind();
  void setSurfaceSelectionSummary(SurfaceSelectionSummary summary);
  void setMeasurementCircleBoundaries(std::vector<MeasurementCircleBoundary> boundaries, std::string diagnostic = {});
  [[nodiscard]] bool measurementProbesThickness() const;
  [[nodiscard]] const MeasurementThicknessControls &measurementThicknessControls() const;
  void setMeasurementThicknessPreview(MeasurementThicknessPreview preview);
  void invalidateMeasurementThicknessPreview();
  [[nodiscard]] std::optional<double> measurementDeclaredScale() const;
  [[nodiscard]] std::optional<double> projectMeasurementDeclaredScale() const { return declaredMeasurementScale_; }
  void setMeasurementRegionBox(container::renderer::MeasurementRegionBox box);
  void setMeasurementBoxResult(MeasurementBoxSummary summary);
  void invalidateMeasurementBoxResult();
  [[nodiscard]] glm::dvec4 measurementRegionFramebufferBounds(
      const GuiPanelBounds &clipBounds, glm::dvec2 framebufferExtent) const;
  void drawMeasurementRegionOverlay(const GuiPanelBounds &clipBounds,
                                    const glm::dmat4 &viewProjection, ViewportTool tool,
                                    std::span<const glm::dvec2> framebufferPath,
                                    glm::dvec2 framebufferExtent,
                                    std::span<const std::array<glm::dvec3, 3>> clippedSourceTriangles = {},
                                    std::span<const std::array<glm::dvec3, 3>> clippedSolidBoundary = {}) const;
  void drawSurfaceSelectionOverlay(
      const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection, ViewportTool tool,
      std::span<const std::array<glm::dvec3, 3>> triangles,
      std::span<const std::array<glm::dvec3, 2>> boundaryEdges,
      std::span<const std::array<glm::dvec3, 2>> nonManifoldEdges,
      const std::optional<std::array<glm::dvec3, 3>> &hover,
      std::span<const std::array<glm::dvec3, 2>> volumeOffendingEdges = {}) const;
  void setMeasurementSceneScale(std::optional<double> metersPerRendererUnit);
  void updateMeasurementCandidate(std::optional<MeasurementCandidate> candidate);
  void setMeasurementCandidateAnnotationSource(std::optional<container::util::ReviewMeasurementAnchorSource> source);
  bool commitMeasurementCandidate();
  [[nodiscard]] bool canStartDistanceMeasurement() const {
    return measurementMode_ == MeasurementMode::TwoPoint && !measurementEditingIndex_ && measurementPoints_.empty();
  }
  bool undoMeasurementPoint();
  bool finishMeasurement();
  void cancelMeasurement();
  void resetMeasurements(bool keepAnnotations = false);
  [[nodiscard]] std::vector<container::util::ReviewMeasurement> measurementAnnotations() const;
  [[nodiscard]] const container::util::ReviewMeasurement* measurementAnnotation(uint32_t id) const;
  bool openMeasurementAnnotation(uint32_t id);
  void reserveMeasurementAnnotationIdsThrough(uint32_t largest);
  bool appendMeasurementAnnotation(container::util::ReviewMeasurement record,
                                  std::optional<uint32_t> replaceId = {});
  void restoreMeasurementAnnotations(std::span<const container::util::ReviewMeasurement> records);
  void updateMeasurementAnnotationObservations(std::span<const container::util::ReviewMeasurement> records);
  [[nodiscard]] uint64_t measurementAnnotationRevision() const { return measurementAnnotationRevision_; }
  [[nodiscard]] std::optional<std::string> consumeMeasurementCsvExportRequest() {
    return std::exchange(measurementCsvExportRequest_, std::nullopt);
  }
  void drawMeasurementAnnotationsOverlay(const GuiPanelBounds &clipBounds,
                                         const glm::dmat4 &viewProjection) const;
  void drawMeasurementsWindow(const GuiPanelBounds &workArea, ViewportTool tool);
  void drawMeasurementOverlay(const GuiPanelBounds &clipBounds,
                              const glm::dmat4 &viewProjection,
                              ViewportTool tool) const;

  void drawEditorStatusBar();

  [[nodiscard]] GuiWorkspaceLayout workspaceLayout(bool showSensors,
                                                   bool showReplay) const;
  [[nodiscard]] bool beginWorkspacePanel(const char *name,
                                         const GuiPanelBounds &panel) const;

  void drawViewportNavigationOverlay(
      const GuiPanelBounds &workArea,
      const ViewportNavigationState &state,
      const std::function<void(CameraViewPreset)> &setViewPreset,
      const std::function<void(float, float)> &freeRotate,
      const std::function<void(float, float)> &panView,
      const std::function<void(CameraProjectionMode)> &setProjectionMode);

  void drawSceneControls(
      const container::scene::SceneGraph &sceneGraph,
      const std::function<void(container::renderer::ScenePrimitiveKind)>
          &addScenePrimitive,
      const TransformControls &cameraTransform,
      const std::function<void(const TransformControls &)>
          &applyCameraTransform,
      const TransformControls &sceneTransform,
      const std::function<void(const TransformControls &)> &applySceneTransform,
      const glm::vec3 &directionalLightPosition,
      const container::gpu::LightingData &lightingData,
      const std::vector<container::gpu::PointLightData> &pointLights,
      const std::vector<container::renderer::EditableLightEntity>
          &editableLights,
      container::renderer::EditableLightId selectedEditableLight,
      const std::function<void(container::renderer::EditableLightId)>
          &selectEditableLight,
      uint32_t selectedMeshNode, const BimInspectionState &bimInspection,
      const std::function<ViewpointSnapshotState()> &currentViewpoint,
      const std::function<bool(const ViewpointSnapshotState &)>
          &restoreViewpoint,
      uint32_t rootSceneNode,
      const std::function<void(uint32_t)> &selectMeshNode,
      const std::function<void(uint32_t)> &focusSceneNode,
      const std::function<void(uint32_t, bool)> &setSceneNodeVisible,
      const std::function<void(uint32_t, std::optional<uint32_t>)>
          &reparentSceneNode,
      const TransformControls &meshTransform,
      const std::function<void(uint32_t, const TransformControls &)>
          &applyMeshTransform,
      const std::function<void(uint32_t, bool)> &setSceneNodeSelectable = {},
      const std::function<void(uint32_t, bool)> &setSceneNodeHoverable = {},
      const GltfInspectorSource& gltfSource = {},
      std::string_view activeModelPath = {}, bool showSensors = false,
      bool showReplay = false,
      const std::function<void(std::optional<uint32_t>)> &setSceneIsolation = {});

  // Widget-only entry point; caller owns the current ImGui frame/window.
  // The transform snapshot belongs to selectedNode; picker changes wait for
  // the caller's refreshed snapshot before exposing the next node's inspector.
  void drawSceneNodeControls(
      const container::scene::SceneGraph &sceneGraph, uint32_t selectedNode,
      const TransformControls &selectedTransform,
      const std::function<void(uint32_t)> &selectNode,
      const std::function<void(uint32_t, const TransformControls &)> &applyTransform);

  // Widget-only entry point; caller owns the current ImGui frame/window.
  void drawSceneHierarchy(
      const container::scene::SceneGraph &sceneGraph, uint32_t rootSceneNode,
      uint32_t selectedMeshNode,
      const std::function<void(uint32_t)> &selectSceneNode,
      const std::function<void(uint32_t)> &focusSceneNode,
      const std::function<void(uint32_t, bool)> &setSceneNodeVisible,
      const std::function<void(uint32_t, std::optional<uint32_t>)>
          &reparentSceneNode,
      const std::function<void(uint32_t, bool)> &setSceneNodeSelectable = {},
      const std::function<void(uint32_t, bool)> &setSceneNodeHoverable = {},
      const std::function<void(std::optional<uint32_t>)> &setSceneIsolation = {});
  void
  setSceneHierarchyNodeExpanded(const container::scene::SceneGraph &sceneGraph,
                                uint32_t nodeIndex, bool expanded);
  [[nodiscard]] SceneHierarchyUiStatistics sceneHierarchyStatistics() const {
    return {sceneHierarchyCache_.rows().size(), sceneHierarchySubmittedRows_,
            sceneHierarchyCache_.rebuildCount(),
            sceneHierarchyCache_.cachedBytes()};
  }
  // Hierarchy widgets queue edits; the renderer consumes them after drawing.
  // Graph identity prevents a delayed request from editing a replacement scene.
  void queueSceneNodeAuthoringRequest(SceneNodeAuthoringRequest request);
  [[nodiscard]] std::optional<SceneNodeAuthoringRequest>
  consumeSceneNodeAuthoringRequest();
  void resetSceneNodeAuthoring();
  void setLightEditSnapshot(container::renderer::LightEditSnapshot snapshot) {lightEditControls_.setSnapshot(std::move(snapshot));}
  [[nodiscard]] const container::renderer::LightEditSnapshot& lightEditSnapshot() const noexcept {return lightEditControls_.snapshot();}
  void drawLightEditInspector() {lightEditControls_.draw();}
  void queueLightEditRequest(container::renderer::LightEditRequest request) {lightEditControls_.queue(request);}
  [[nodiscard]] std::vector<container::renderer::LightEditRequest> consumeLightEditRequests() {return lightEditControls_.consume();}
  void finishLightEditGesture(bool cancel=false) {lightEditControls_.finishGesture(cancel);}
  [[nodiscard]] bool lightEditGestureActive() const noexcept {return lightEditControls_.gestureActive();}
  [[nodiscard]] bool hasPendingLightEditRequests() const noexcept {return lightEditControls_.hasPending();}
  void queueLightAddRequest(container::renderer::EditableLightType type) {lightEditControls_.queueAdd(type);}
  [[nodiscard]] std::optional<container::renderer::EditableLightType> consumeLightAddRequest() noexcept {return lightEditControls_.consumeAdd();}
  [[nodiscard]] const LightReceiverEditorContext& lightReceiverEditorContext() const noexcept {
    return lightEditControls_.receiverContext();
  }
  void setLightReceiverEditorContext(LightReceiverEditorContext context) {
    lightEditControls_.setReceiverContext(std::move(context));
  }
  void setLightReceiverCollectionRows(std::vector<LightReceiverCollectionRow> rows) {
    lightEditControls_.setReceiverRows(std::move(rows));
  }
  [[nodiscard]] std::optional<LightReceiverEditRequest> consumeLightReceiverEdit() {
    return lightEditControls_.consumeReceiverEdit();
  }
  void setMaterialInspectorSnapshot(MaterialInspectorSnapshot snapshot);
  [[nodiscard]] const MaterialInspectorSnapshot& materialInspectorSnapshot() const { return materialInspector_; }
  // Widget-only entry point; also used by drawSceneControls.
  void drawMaterialInspector(std::span<const tinygltf::Image> gltfArchiveImages = {});
  void queueMaterialEditRequest(QueuedMaterialEdit request);
  // Ordered, bounded batch preserves Begin/Update/End emitted in one frame.
  [[nodiscard]] std::vector<QueuedMaterialEdit> consumeMaterialEditRequests();
  void queueMaterialBindingSelectionRequest(uint32_t bindingGraphNode);
  [[nodiscard]] std::optional<MaterialBindingSelectionRequest> consumeMaterialBindingSelectionRequest();
  // One guarded action at a time. It does not end the current factor gesture;
  // the coordinator first stages the entire successor, then finishes history.
  void queueMaterialBindingOperationRequest(MaterialBindingOperationRequest request);
  [[nodiscard]] std::optional<MaterialBindingOperationRequest> consumeMaterialBindingOperationRequest();
  void queueMaterialTextureEditRequest(QueuedMaterialTextureEdit request);
  [[nodiscard]] std::optional<QueuedMaterialTextureEdit> consumeMaterialTextureEditRequest();
  void queueMaterialCatalogSelectionRequest(MaterialCatalogSelectionRequest);
  [[nodiscard]] std::optional<MaterialCatalogSelectionRequest> consumeMaterialCatalogSelectionRequest();
  void queueMaterialRetirementRequest(MaterialRetirementRequest);
  [[nodiscard]] std::optional<MaterialRetirementRequest> consumeMaterialRetirementRequest();
  void setResourceCatalogSnapshot(ResourceCatalogSnapshot);
  [[nodiscard]] const ResourceCatalogSnapshot& resourceCatalogSnapshot() const { return resourceCatalog_; }
  void queueResourceCatalogSelectionRequest(ResourceCatalogSelectionRequest);
  [[nodiscard]] std::optional<ResourceCatalogSelectionRequest> consumeResourceCatalogSelectionRequest();
  void queueResourceRetirementRequest(ResourceRetirementRequest);
  [[nodiscard]] std::optional<ResourceRetirementRequest> consumeResourceRetirementRequest();
  void drawResourceCatalog(std::span<const tinygltf::Image> gltfArchiveImages);
  void drawGltfSceneSelector();
  void drawMaterialVariantSelector();
  void drawBimElementBrowser(const BimInspectionState &inspection,
                             bool focusSearch = false);
  void drawBimSpatialHierarchy(const BimInspectionState &inspection,
                               bool openRequested);
  void drawBimSunHoursPanel(const BimInspectionState &inspection);
  [[nodiscard]] const BimElementSearchCache &bimElementSearchCache() const {
    return bimElementSearchCache_;
  }

  [[nodiscard]] bool isCapturingInput() const;
  [[nodiscard]] bool isCapturingMouse() const;
  [[nodiscard]] bool isCapturingKeyboard() const;
  [[nodiscard]] SceneViewportMode sceneViewportMode() const {
    return sceneViewportMode_;
  }
  void setSceneViewportMode(SceneViewportMode mode) {
    sceneViewportMode_ = mode;
  }
  [[nodiscard]] bool renderPreviewMode() const {
    return sceneViewportMode_ == SceneViewportMode::RenderPreview;
  }
  [[nodiscard]] bool editorOverlaysEnabled() const override {
    return sceneViewportMode_ == SceneViewportMode::Editor &&
           !renderPreviewMode();
  }
  [[nodiscard]] bool showGeometryOverlay() const override {
    return editorOverlaysEnabled() && showGeometryOverlay_;
  }
  void setEditorDiagnostics(bool vertices, bool normalValidation) {
    showGeometryOverlay_ = vertices;
    normalValidationSettings_.enabled = normalValidation;
  }
  [[nodiscard]] bool showLightGizmos() const override {
    return editorOverlaysEnabled() && showLightGizmos_;
  }
  [[nodiscard]] bool showNormalDiagCube() const {
    return editorOverlaysEnabled() && showNormalDiagCube_;
  }
  [[nodiscard]] bool showNormalValidation() const {
    return editorOverlaysEnabled() && normalValidationSettings_.enabled;
  }
  [[nodiscard]] const container::gpu::NormalValidationSettings &
  normalValidationSettings() const override {
    return normalValidationSettings_;
  }
  [[nodiscard]] GBufferViewMode gBufferViewMode() const override {
    return gBufferViewMode_;
  }
  void setGBufferViewMode(GBufferViewMode mode) { gBufferViewMode_ = mode; }
  [[nodiscard]] const WireframeSettings &wireframeSettings() const {
    return wireframeSettings_;
  }
  void setWireframeSettings(WireframeSettings settings) {
    wireframeSettings_ = settings;
  }
  [[nodiscard]] const BimFilterState &bimFilterState() const {
    return bimFilterState_;
  }
  [[nodiscard]] const BimPhaseTimelineUiState &
  bimPhaseTimelineUiState() const {
    return bimPhaseTimelineUiState_;
  }
  void setBimConstructionScheduleUiState(BimConstructionScheduleUiState state);
  void setBimTakeoffUiState(BimTakeoffUiState state);
  void openBimTakeoff();
  [[nodiscard]] bool bimTakeoffVisible() const { return bimTakeoffVisible_; }
  [[nodiscard]] std::optional<BimTakeoffCommand> consumeBimTakeoffCommand();
  [[nodiscard]] BimConstructionScheduleUiRequests consumeBimConstructionScheduleUiRequests();
  void setBimRevisionCompareUiState(BimRevisionCompareUiState state);
  [[nodiscard]] BimRevisionCompareUiRequests consumeBimRevisionCompareUiRequests();
  void setBimIdsValidationUiState(BimIdsValidationUiState state);
  [[nodiscard]] BimIdsValidationUiRequests consumeBimIdsValidationUiRequests();
  void setIfcSourcesUiState(IfcSourcesUiState state);
  [[nodiscard]] std::optional<IfcSourcesRequest> consumeIfcSourcesRequest();
  void drawBimRevisionCompareOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection,
                                     std::span<const std::array<glm::dvec3, 2>> before,
                                     std::span<const std::array<glm::dvec3, 2>> after) const;
  [[nodiscard]] const BimFloorPlanOverlayState &
  bimFloorPlanOverlayState() const {
    return bimFloorPlanOverlayState_;
  }
  [[nodiscard]] const container::renderer::BimServiceRouteOverlaySettings &
  bimServiceRouteOverlaySettings() const {
    return bimServiceRouteOverlaySettings_;
  }
  [[nodiscard]] BimElevationTechnicalStyle appliedBimElevationStyle() const {
    return appliedBimElevationStyle_;
  }
  [[nodiscard]] std::optional<BimElevationViewRequest>
  consumeBimElevationViewRequest() {
    auto request = bimElevationViewRequest_;
    bimElevationViewRequest_.reset();
    return request;
  }
  void applyBimElevationDisplayIntent(const BimElevationViewRequest &request);
  [[nodiscard]] std::optional<BimDrawingExportUiState>
  consumeBimDrawingExportRequest() {
    if (!bimDrawingExportUiState_.exportRequested) {
      return std::nullopt;
    }
    BimDrawingExportUiState request = bimDrawingExportUiState_;
    bimDrawingExportUiState_.exportRequested = false;
    return request;
  }
  [[nodiscard]] const BimLayerVisibilityState &bimLayerVisibilityState() const {
    return bimLayerVisibilityState_;
  }
  [[nodiscard]] std::optional<BimHardClashRunRequest>
  consumeBimHardClashRunRequest() {
    return std::exchange(bimHardClashRunRequest_, std::nullopt);
  }
  [[nodiscard]] bool consumeBimHardClashCancelRequest() {
    return std::exchange(bimHardClashCancelRequest_, false);
  }
  [[nodiscard]] std::optional<size_t> consumeBimHardClashSelectRequest() {
    return std::exchange(bimHardClashSelectRequest_, std::nullopt);
  }
  [[nodiscard]] std::optional<BimHardClashSaveViewpointRequest>
  consumeBimHardClashSaveViewpointRequest() {
    return std::exchange(bimHardClashSaveViewpointRequest_, std::nullopt);
  }
  void setBimHardClashState(BimHardClashUiState state);
  void setBimCoordinationState(std::shared_ptr<const CoordinationChecks> checks,
                               std::string liveId, bool dirty, std::string focusId = {});
  [[nodiscard]] std::optional<BimCoordinationCommand> consumeBimCoordinationCommand() {
    return std::exchange(coordinationCommand_, std::nullopt);
  }
  void drawBimClearanceOverlay(const GuiPanelBounds &clipBounds, const glm::mat4 &viewProjection,
                               const glm::vec3 &first, const glm::vec3 &second,
                               double clearanceMeters, const char *relation) const;
  [[nodiscard]] std::optional<container::renderer::BimSunHoursSettings>
  consumeBimSunHoursRunRequest() {
    return std::exchange(bimSunHoursRunRequest_, std::nullopt);
  }
  [[nodiscard]] bool consumeBimSunHoursCancelRequest() {
    return std::exchange(bimSunHoursCancelRequest_, false);
  }
  [[nodiscard]] std::optional<std::string> consumeBimSunHoursExportRequest() {
    return std::exchange(bimSunHoursExportRequest_, std::nullopt);
  }
  void setBimSunHoursState(BimSunHoursUiState state);
  [[nodiscard]] bool bimSunHoursViewportVisible() const {
    return bimSunHoursViewportVisible_;
  }
  [[nodiscard]] std::optional<size_t> bimSunHoursSelectedCell() const {
    return bimSunHoursSelectedCell_;
  }
  [[nodiscard]] std::span<
      const container::renderer::BimCoordinationOverlayIssuePin>
  bimIssueOverlayPins() const;
  [[nodiscard]] container::renderer::BimSemanticColorMode
  bimSemanticColorMode() const {
    return bimSemanticColorMode_;
  }
  [[nodiscard]] const SectionPlaneState &sectionPlaneState() const {
    return sectionPlaneState_;
  }
  void setSectionPlaneState(const SectionPlaneState &state);
  void applyViewpointPresentation(const ViewpointPresentationState &state);
  void applyViewpointBimFilters(const BimFilterState &filter,
                                const BimPhaseTimelineUiState &timeline);
  bool consumeClearBcfVisibilityRequest() {
    return std::exchange(clearBcfVisibilityRequested_, false);
  }
  void setSectionPlaneVisualEditable(bool editable);
  [[nodiscard]] const BimBoxClipUiState &bimBoxClipState() const {
    return bimBoxClipState_;
  }
  [[nodiscard]] const BimLodStreamingUiState &bimLodStreamingUiState() const {
    return bimLodStreamingUiState_;
  }
  [[nodiscard]] const BimClipCapHatchingUiState &
  bimClipCapHatchingUiState() const {
    return bimClipCapHatchingUiState_;
  }
  [[nodiscard]] bool wireframeSupported() const { return wireframeSupported_; }
  [[nodiscard]] const std::string &statusMessage() const {
    return statusMessage_;
  }
  [[nodiscard]] const std::string &environmentStatus() const {
    return environmentStatus_;
  }
  void setStatusMessage(std::string status) {
    statusMessage_ = std::move(status);
  }
  void setEnvironmentStatus(std::string status) {
    environmentStatus_ = std::move(status);
  }
  void setEnvironmentLoading(bool loading) { environmentLoading_ = loading; }
  [[nodiscard]] std::string consumeEnvironmentRequest();
  [[nodiscard]] std::optional<container::renderer::SkySettings> consumeSkyRequest();
  [[nodiscard]] bool consumeAuthoredSkyRequest();
  void setSkyDraft(container::renderer::SkySettings settings) { skyDraft_ = settings; }
  void setWireframeCapabilities(bool supported, bool rasterModeSupported,
                                bool wideLineSupported,
                                bool lineListWideLinesSupported);
  void setCullStats(uint32_t total, uint32_t frustumPassed,
                    uint32_t occlusionPassed);
  void setLightCullingStats(const container::gpu::LightCullingStats &stats);
  void setRendererTelemetry(
      const container::renderer::RendererTelemetryView &telemetry);
  void setRendererDiagnosticsSession(GuiRendererDiagnosticsSession session) {
    rendererDiagnosticsSession_ = std::move(session);
  }
  [[nodiscard]] std::string rendererDiagnosticsSessionReport() const;
  [[nodiscard]] container::renderer::AssetStreamingOverlay assetStreamingOverlay() const noexcept {
    return assetStreamingOverlay_;
  }
  void setAssetStreamingOverlay(container::renderer::AssetStreamingOverlay overlay) noexcept {
    assetStreamingOverlay_ = overlay;
  }
  [[nodiscard]] bool assetStreamingDiagnosticsRequested() const noexcept {
    return assetStreamingDetailsOpen_ ||
           assetStreamingOverlay_ != container::renderer::AssetStreamingOverlay::Off;
  }
  void setAssetStreamingSummary(const container::renderer::AssetStreamingSummary& summary) noexcept {
    assetStreamingSummary_ = summary;
  }
  void drawAssetStreamingOverlay(std::span<const container::renderer::AssetStreamingMarker> markers);
  void setGpuHardwareMonitor(const container::renderer::GpuHardwareMonitor* monitor) {
    gpuHardwareMonitor_ = monitor;
  }
  void setLightingSettings(const container::gpu::LightingSettings &settings);
  void setOpenVdbVolumeState(
      bool loaded, const container::renderer::OpenVdbVolumeSettings &settings,
      std::string source, bool hasTemperature = false) {
    openVdbVolumeLoaded_ = loaded;
    openVdbVolumeSettings_ = settings;
    openVdbVolumeSource_ = std::move(source);
    openVdbHasTemperature_ = hasTemperature;
  }
  [[nodiscard]] const container::renderer::OpenVdbVolumeSettings &
  openVdbVolumeSettings() const { return openVdbVolumeSettings_; }
  void setOpenVdbSequenceState(OpenVdbSequenceControls state) { openVdbSequence_ = state; }
  [[nodiscard]] const OpenVdbSequenceControls& openVdbSequenceControls() const { return openVdbSequence_; }
  std::optional<uint32_t> consumeOpenVdbSequenceSeek() {
    return std::exchange(pendingOpenVdbSequenceSeek_, std::nullopt);
  }
  [[nodiscard]] const container::gpu::LightingSettings &
  lightingSettings() const {
    return lightingSettings_;
  }
  [[nodiscard]] const container::gpu::ShadowSettings& shadowSettings() const {
    return shadowSettings_;
  }
  void setAreaShadowQuality(uint32_t quality) {
    shadowSettings_.areaShadowQuality = std::min(quality, 3u);
  }
  void setLtcStatus(std::string status) { ltcStatus_ = std::move(status); }
  void setFreezeCulling(bool frozen);
  [[nodiscard]] container::renderer::RayShadowSettings &rayShadowSettings() {
    return rayShadowSettings_;
  }
  void setRayShadowSupport(bool supported, std::string status) {
    rayShadowSupported_ = supported;
    rayShadowStatus_ = std::move(status);
  }
  void setVolumetricFogState(const container::renderer::VolumetricFogSettings &settings,
                            std::string status) {
    volumetricFogSettings_ = settings;
    volumetricFogStatus_ = std::move(status);
  }
  [[nodiscard]] const container::renderer::VolumetricFogSettings &volumetricFogSettings() const {
    return volumetricFogSettings_;
  }
  void setDdgiState(const container::renderer::DdgiSettings &settings,
                    GuiDdgiRuntimeState runtime);
  [[nodiscard]] const container::renderer::DdgiSettings &ddgiSettings() const {
    return ddgiSettings_;
  }
  // Validate an edit before exposing it to the Vulkan owner. Failed edits keep
  // the last valid settings and a message for the controls panel.
  bool trySetDdgiSettings(const container::renderer::DdgiSettings &settings);
  // A one-shot request. The frontend computes current world bounds and applies
  // the fit after the UI frame; controls never replace submitted GPU resources.
  bool requestDdgiSceneFit(uint32_t maxProbes);
  bool requestDdgiDetailFit(uint32_t maxProbes);
  [[nodiscard]] std::optional<uint32_t> consumeDdgiDetailFitRequest();
  struct DdgiRoomPlanRequest {
    enum class Action { Preview, Apply, Discard };
    Action action{};
    uint32_t maxProbes{};
  };
  struct DdgiRoomPlanUiState {
    bool modelAvailable{}, running{}, canApply{};
    std::shared_ptr<const container::renderer::DdgiBimRoomPlan> result;
    std::string diagnostic;
  };
  void setDdgiRoomPlanUiState(DdgiRoomPlanUiState state) { ddgiRoomPlanUi_ = std::move(state); }
  [[nodiscard]] std::optional<DdgiRoomPlanRequest> consumeDdgiRoomPlanRequest() {
    return std::exchange(ddgiRoomPlanRequest_, std::nullopt);
  }
  enum class DdgiPresetAction { Save, Load };
  void requestDdgiPreset(DdgiPresetAction action) { pendingDdgiPreset_ = action; }
  [[nodiscard]] std::optional<DdgiPresetAction> consumeDdgiPresetRequest();
  void setDdgiPresetStatus(std::string path, std::string status) {
    ddgiPresetPath_ = std::move(path);
    ddgiPresetStatus_ = std::move(status);
  }
  bool selectDdgiVolume(uint32_t index);
  bool addDdgiDetailVolume();
  bool removeDdgiDetailVolume(uint32_t index);
  [[nodiscard]] std::optional<uint32_t> consumeDdgiSceneFitRequest();
  void acceptDdgiSceneFit(const container::renderer::DdgiSettings &settings,
                         std::string status);
  void rejectDdgiSettings(const container::renderer::DdgiSettings &retained,
                          std::string error);
  [[nodiscard]] const std::string &ddgiControlError() const {
    return ddgiControlError_;
  }
  void setGfxCaptureStatus(std::string status) {
    gfxCaptureStatus_ = std::move(status);
  }
  [[nodiscard]] bool freezeCullingRequested() const { return freezeCulling_; }

  void setTemporalSettings(const container::temporal::Settings &settings,
                           uint64_t bytes, uint64_t frame, uint32_t epoch,
                           const std::string &reason, glm::uvec2 extent,
                           uint64_t allocatedBytes, float resolveGpuMs) {
    temporalSettings_ = settings;
    temporalBytes_ = bytes;
    temporalFrame_ = frame;
    temporalEpoch_ = epoch;
    temporalResetReason_ = reason;
    temporalExtent_ = extent;
    temporalAllocatedBytes_ = allocatedBytes;
    temporalResolveGpuMs_ = resolveGpuMs;
  }
  const container::temporal::Settings &temporalSettings() const {
    return temporalSettings_;
  }
  void setUpscaling(container::renderer::UpscaleSelection selection) { upscaling_ = selection; }
  [[nodiscard]] container::renderer::UpscaleSelection upscaling() const { return upscaling_; }
  void setUpscalingStatus(std::optional<container::renderer::UpscaleBackend> active, std::string_view status) {
    activeUpscaler_ = active;
    upscalingStatus_ = status;
  }
  bool consumeTemporalReset() {
    return std::exchange(temporalResetRequested_, false);
  }
  // Bloom settings (bidirectional sync with BloomManager).
  void setBloomSettings(bool enabled, float threshold, float knee,
                        float intensity, float radius);
  [[nodiscard]] bool bloomEnabled() const { return bloomEnabled_; }
  [[nodiscard]] float bloomThreshold() const { return bloomThreshold_; }
  [[nodiscard]] float bloomKnee() const { return bloomKnee_; }
  [[nodiscard]] float bloomIntensity() const { return bloomIntensity_; }
  [[nodiscard]] float bloomRadius() const { return bloomRadius_; }
  [[nodiscard]] auto displayGrade() const { return displayGrade_; }
  void setDisplayGrade(container::renderer::DisplayGrade grade) { displayGrade_ = grade; }
  [[nodiscard]] const container::gpu::ExposureSettings& exposureSettings() const {
    return exposureSettings_;
  }
  void setExposureSettings(const container::gpu::ExposureSettings& settings) {
    exposureSettings_ = settings;
  }
  [[nodiscard]] float postProcessExposure() const {
    return exposureSettings_.manualExposure;
  }

  // Render pass toggles (bidirectional sync with RenderGraph).
  void setRenderPassList(const std::vector<RenderPassToggle> &passes);
  [[nodiscard]] std::vector<RenderPassToggle> &renderPassToggles() {
    return renderPassToggles_;
  }
  [[nodiscard]] const std::vector<RenderPassToggle> &renderPassToggles() const {
    return renderPassToggles_;
  }

private:
  void finishMaterialInspectorGesture(bool cancel);
  bool canUndoEdit_{false}, canRedoEdit_{false};
  std::string undoEditLabel_, redoEditLabel_;
  EditHistoryRequest editHistoryRequest_{EditHistoryRequest::None};
  EditorHistoryRoute editorHistory_;
  bool historyButtonActive_{};
  void updateEditorHistoryRoute();
  void requestEditorHistory(EditHistoryRequest request);
  GltfAnimationControls gltfAnimationControls_{};
  MaterialVariantControls materialVariantControls_{};
  MaterialVariantControls gltfSceneControls_{};
  std::optional<std::string> sceneSaveRequest_{};
  std::optional<std::string> linkedSceneSaveRequest_{};
  ReviewProjectUiState reviewProjectUiState_{};
  struct ReviewHandoffPanel;
  std::shared_ptr<ReviewHandoffPanel> reviewHandoffPanel_;
  std::optional<ReviewHandoffRequest> reviewHandoffRequest_;
  ReviewSceneObjectControls reviewSceneObjectControls_;
  std::optional<ReviewProjectRequest> reviewProjectRequest_{};
  ReviewInspectionUiState reviewInspectionUiState_;
  ReviewInspectionEvidenceQuery reviewInspectionEvidenceQuery_;
  ReviewInspectionEvidenceDetailQuery reviewInspectionEvidenceDetailQuery_;
  ReviewInspectionEvidenceScope reviewInspectionEvidenceScope_{ReviewInspectionEvidenceScope::All};
  std::optional<uint32_t> reviewInspectionEvidenceSelection_;
  std::optional<uint64_t> reviewInspectionEvidenceTile_;
  uint64_t reviewInspectionEvidenceGeneration_{};
  std::optional<ReviewInspectionEvidenceRequest> reviewInspectionEvidenceRequest_;
  std::optional<ReviewInspectionRequest> reviewInspectionRequest_;
  util::InspectionCharacteristic reviewInspectionDraft_;
  std::optional<uint32_t> selectedInspectionCharacteristicId_, inspectionMeasurementChoice_;
  bool reviewInspectionVisible_{}, reviewInspectionFocus_{}, reviewInspectionShowDraft_{}, reviewInspectionFocusDraft_{};
  bool reviewInspectionAdding_{};
  std::optional<ReviewInspectionCommand> reviewInspectionFileAction_;
  std::optional<uint32_t> reviewInspectionFileCharacteristic_;
  std::optional<uint32_t> reviewInspectionRemoveId_;
  bool reviewInspectionFileRequested_{}, reviewInspectionReplaceExisting_{};
  std::string reviewInspectionPathInput_, reviewInspectionPathError_;
  std::optional<ReviewProjectCommand> reviewProjectFileDialog_{};
  bool reviewProjectFileDialogRequested_{};
  std::string reviewProjectFilePathInput_, reviewProjectFileError_;
  bool reviewProjectSourcesVisible_{}, reviewProjectSourcesFocus_{};
  std::string selectedReviewProjectSource_;
  bool reviewProjectRelinkDialogRequested_{};
  std::string reviewProjectRelinkKey_, reviewProjectRelinkPathInput_, reviewProjectRelinkError_;
  std::optional<std::string> reviewProjectRelinkInspectedInput_{};
  ReviewRecoveryUiState reviewRecoveryUiState_{};
  std::optional<ReviewRecoveryRequest> reviewRecoveryRequest_{};
  bool reviewRecoveryStartupPresented_{}, reviewRecoveryVisible_{}, reviewRecoveryFocus_{};
  std::string selectedReviewRecoveryCandidate_, reviewRecoveryDiscardCandidate_;
  RenderSetupUiState renderSetupState_{};
  std::optional<RenderSetupRequest> renderSetupRequest_{};
  std::string renderSetupNameInput_{};
  std::string selectedRenderSetupName_{};
  std::string renderSetupPathInput_{"render-setups.json"};
  bool linkedSceneSaveAvailable_{};
  std::function<bool(uint32_t)> linkedNodeReadOnly_, canMakeLinkedNodeEditable_;
  std::string savedScenePath_{};
  std::string sceneSavePathInput_{"scene.glb"};
  std::string imageExportPathInput_{"capture"};
  ImageExportRequest imageExportRequest_{};
  bool shaderReloadRequested_{false};
  bool gpuHierarchyTransforms_{false};
  std::optional<uint64_t> sceneEditGesture_{};
  uint64_t nextSceneEditGesture_{0};
  bool sceneEditGestureActive_{false};
  container::temporal::Settings temporalSettings_{};
  container::renderer::UpscaleSelection upscaling_{};
  std::optional<container::renderer::UpscaleBackend> activeUpscaler_{};
  std::string upscalingStatus_{};
  std::string gfxCaptureStatus_{"Disabled. Launch with tools/gfxreconstruct.ps1 capture to collect Vulkan captures and runtime metadata."};
  uint64_t temporalBytes_{0}, temporalFrame_{0};
  glm::uvec2 temporalExtent_{};
  uint64_t temporalAllocatedBytes_{0};
  float temporalResolveGpuMs_{0};
  uint32_t temporalEpoch_{0};
  std::string temporalResetReason_{};
  bool temporalResetRequested_{false};
  void ensureInitialized() const;
  void discoverSampleModels();
  [[nodiscard]] GuiPanelBounds drawEditorDockspace(bool showSensors, bool showReplay,
                                                    bool resetLayout, bool dockVideo);
  enum class ControlsSection {
    None, Project, GltfScene, Hierarchy, Selection, Material, Variants,
    Animation, RenderSetups, Physics, Volumes, Rendering, Lighting, Shadows,
    VolumetricFog, Ddgi, PostProcess, Transforms, Bim, BimFind, BimProperties,
    BimViewpoints
  };
  void processEditorKeyboardShortcuts();
  void drawOpenModelDialog(const GuiPanelBounds &workArea);
  enum class RendererDiagnosticsTab { Overview, Viewport, Window, Timing, Passes, AssetStreaming, Logs };
  enum class RendererDiagnosticsWindowAction { Dock, Float, Expand, Restore };
  struct RendererDiagnosticsPlacement {
    uint32_t dockId{};
    GuiPanelBounds bounds;
  };
  void openRendererDiagnostics(std::optional<RendererDiagnosticsTab> tab = std::nullopt);
  void openRendererDiagnosticsWarnings();
  void drawRendererTelemetryWindow(const GuiPanelBounds &workArea);
  void drawBimConstructionSchedule();
  void drawBimTakeoff();
  void drawBimTakeoffResults();
  void drawBimRevisionComparePanel();
  void drawBimIdsValidationPanel();
  void openIfcSources();
  void drawIfcSources(const GuiPanelBounds &workArea);
  void openIfcSiteMap();
  void drawIfcSiteMap(const GuiPanelBounds &workArea);
  void openSurveyRegistration();
  void drawSurveyRegistration(const GuiPanelBounds &workArea);
  void selectIfcSource(const IfcSourcesUiRow &source);
  void queueIfcSourcesRequest(IfcSourcesRequest request);
  void drawIfcSiteFrame();
  void drawIfcSiteLayers(const util::SiteWorkspace &site);
  void drawIfcNeuralCaptures(const util::SiteWorkspace& site);
  void drawIfcSiteChecks(const util::SiteWorkspace &site);
  void drawIfcSiteSection(const util::SiteWorkspace &site);
  void drawIfcSectionGeology(const util::SiteWorkspace& site);
  void drawIfcSiteEarthworks(const util::SiteWorkspace &site);
  void drawIfcTerrainLayer(const util::SiteLayer &layer);
  void drawIfcTerrainPick();
  [[nodiscard]] std::string_view ifcSourceLabel(std::string_view scopedSourceId) const;
  [[nodiscard]] std::pair<std::string_view, std::string_view> rendererDiagnosticsCurrentDisplay() const;
  void drawRendererDiagnosticsActionsMenu(bool canDock);
  void copyRendererDiagnosticsWindowDetails();
  void drawRendererDiagnosticsSaveDialog();
  void drawRendererDiagnosticsOverview();
  [[nodiscard]] const char *rasterDisplayLabel() const;
  void drawRasterDisplaySelector(const char *label);
  void drawReferenceDisplaySelector(const char *label);
  void drawRendererDiagnosticsViewport();
  void drawRendererDiagnosticsWindow();
  void recordRendererPresentationChanges();
  [[nodiscard]] std::string rendererPresentationChangesReport() const;
  void drawRendererDiagnosticsTiming();
  void drawRendererDiagnosticsPasses();
  void drawRendererDiagnosticsAssets();
  void drawRendererDiagnosticsLogs();
  [[nodiscard]] std::string buildRendererDiagnosticsReportLogs() const;
  enum class MeasurementMode {
    TwoPoint, Chained, PointAngle, EdgeAngle, FaceAngle, SurfaceSelection, PlanarArea, Circle, Thickness
  };
  struct MeasurementAnchor;
  struct SavedMeasurement;
  void clearMeasurementDraft();
  void editSavedMeasurement(size_t index);
  void drawMeasurementAnnotations(bool readOnly = false);
  bool saveMeasurementAnnotation(container::util::ReviewMeasurement record,
                                 std::optional<size_t> replacement = std::nullopt);
  void rememberMeasurementAnnotationEdit();
  void stepMeasurementAnnotationHistory(bool redo);
  [[nodiscard]] bool canFinishMeasurement() const;
  void drawMeasurementAnchors();
  enum class MeasurementFocus { None, AppendCoordinates, EditCoordinates, Finish, Annotation };
  void focusMeasurementItem(MeasurementFocus target);
  void drawSurfaceSelectionControls(bool active);
  void drawMeasurementCircleBoundaries();
  void beginCircleBoundaryRebind(const util::ReviewMeasurement &record);
  [[nodiscard]] renderer::ViewportMeasurementCircle measureDraftCircle() const;
  void drawMeasurementThicknessControls(bool active, bool keyboardEntry, bool escape);
  void drawMeasurementThicknessOverlay(const GuiPanelBounds &clipBounds,
                                       const glm::dmat4 &viewProjection, bool active) const;
  void beginMeasurementThicknessProbe(size_t index, bool replace);
  void beginSurfaceAnnotationRebind(const container::util::ReviewMeasurement& record);
  void drawSurfaceAnnotationButton(container::util::ReviewMeasurementKind kind, const char* label);
  void drawSurfaceAreaValues(const container::renderer::MeasurementScale &scale);
  void drawSurfaceVolumeValues(const container::renderer::MeasurementScale &scale);
  void drawMeasurementSolidValues(std::span<const SurfaceSolidVolumeSummary> solids,
                                  const container::renderer::MeasurementScale &scale,
                                  bool insideBox = false);
  void drawMeasurementBoxResult();
  [[nodiscard]] bool showsMeasurementBoxPreview() const;
  void drawPlanarAreaControls(bool active);
  void editPlanarAreaAnnotation(size_t index);
  bool savePlanarAreaAnnotation();
  [[nodiscard]] bool planarAreaNeedsRebind() const;
  [[nodiscard]] bool hasPlanarAreaDraft() const;
  void drawPlanarAreaOverlay(const GuiPanelBounds &clipBounds,
                             const glm::dmat4 &viewProjection, bool active) const;
  void drawMeasurementSnapControls(MeasurementMode mode);
  void drawMeasurementDisplayUnits();
  void rememberPlanarAreaEdit();
  void resetPlanarVertexSelection();
  bool closePlanarAreaLoop();
  bool setPlanarAreaVertex(MeasurementAnchor anchor,
                           std::optional<size_t> replacement = std::nullopt);
  [[nodiscard]] const container::renderer::PlanarAreaResult *planarAreaResult() const;
  [[nodiscard]] container::renderer::MeasurementScale planarAreaScale() const;
  void drawMeasurementResults();
  [[nodiscard]] MeasurementMode measurementDraftMode() const;
  [[nodiscard]] static bool isAngleMeasurement(MeasurementMode mode);
  [[nodiscard]] static size_t measurementMinimumPointCount(MeasurementMode mode);
  [[nodiscard]] static std::string measurementAnchorLabel(MeasurementMode mode, size_t index);
  [[nodiscard]] static const char *measurementAngleDescription(MeasurementMode mode);
  [[nodiscard]] bool canPlaceMeasurementPoint() const;
  bool setMeasurementAnchor(MeasurementAnchor anchor,
                            std::optional<size_t> replacement = std::nullopt);
  [[nodiscard]] container::renderer::MeasurementScale measurementDraftScale(
      const MeasurementCandidate *prospective = nullptr) const;
  [[nodiscard]] std::optional<container::renderer::ViewportRulerDistance>
  measureDraftPath(double unitsToMeters) const;
  [[nodiscard]] std::optional<container::renderer::ViewportMeasurementAngle> measureDraftAngle() const;
  [[nodiscard]] static std::optional<container::renderer::ViewportMeasurementAngle>
  measureAngle(MeasurementMode mode, std::span<const MeasurementCandidate> points);
  [[nodiscard]] static std::string angleValueLabel(double radians);
  void drawAngleMeasurementOverlay(const GuiPanelBounds &clipBounds,
                                   const glm::dmat4 &viewProjection,
                                   std::span<const MeasurementCandidate> points,
                                   MeasurementMode mode, std::optional<size_t> activePoint,
                                   bool showReadout = true) const;
  void drawDdgiControls();
  void drawDdgiRoomPlanControls();
  void drawBimHardClashPanel(const BimInspectionState &inspection);
  void drawBimCoordination();
  void openBimCoordination();
  void clearStandaloneBcfIssuePins();
  [[nodiscard]] int sampleModelIndexForPath(const std::string &path) const;

  struct BimMeasurementPointState {
    bool captured{false};
    glm::vec3 center{0.0f};
    uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
    std::string label{};
    std::string modelPath{};
    container::renderer::BimSnapKind snapKind{};
  };

  struct MeasurementAnchor {
    MeasurementCandidate point{};
    bool fromGeometry{false};
    container::util::ReviewMeasurementStatus status{container::util::ReviewMeasurementStatus::Unverified};
  };

  struct PlanarMeasurementLoop {
    std::vector<MeasurementAnchor> vertices;
    bool closed{};
  };

  struct PlanarMeasurementOutline {
    std::vector<PlanarMeasurementLoop> loops{1};
    size_t activeLoop{};
    container::renderer::MeasurementAreaPlane plane{
        container::renderer::MeasurementAreaPlane::AsDrawn};
  };

  struct PlanarAreaDraftSnapshot {
    PlanarMeasurementOutline outline;
    std::vector<PlanarMeasurementOutline> history;
  };

  struct SavedMeasurement {
    container::util::ReviewMeasurement record;
    uint64_t bindingRevision{};
  };

  struct BimMeasurementAnnotationState {
    uint32_t id{0};
    std::string label{};
    BimMeasurementPointState pointA{};
    BimMeasurementPointState pointB{};
    BimMeasurementPointState pointC{};
    bool hasPointC{false};
    float distance{0.0f};
    float horizontalDistance{0.0f};
    float elevationDelta{0.0f};
    float slopeAngleDegrees{0.0f};
    float elevationAxisAngleDegrees{0.0f};
    float angleDegrees{0.0f};
    float polygonArea{0.0f};
  };

  struct BimSelectionSetMemberState {
    std::string label{};
    std::string type{};
    std::string storey{};
    std::string material{};
    ViewpointSnapshotState snapshot{};
  };

  struct BimSelectionSetState {
    uint32_t id{0};
    std::string label{};
    std::string sourceScope{};
    std::vector<BimSelectionSetMemberState> members{};
  };

  struct BcfTopicArchiveEntryState {
    uint32_t id{0};
    std::unique_ptr<bcf::BcfTopicFolder> topic{};
    std::string path{};
    size_t viewpointIndex{0};
    bool includeInExport{false};
  };

  struct BcfArchiveMergePanel;
  void openBcfArchiveMerge();
  void drawBcfArchiveMerge();
  void openReviewProjectFileDialog(ReviewProjectCommand command);
  void drawReviewProjectFileDialog();
  void openReviewHandoff();
  void drawReviewHandoff();
  void openReviewProjectSources();
  void drawReviewProjectSources(const GuiPanelBounds &workArea);
  void drawReviewProjectRelinkDialog();
  void drawReviewInspectionRuleDraft();
  void drawReviewInspectionDetails(const ReviewInspectionRow &row);
  void openReviewInspectionFileDialog(ReviewInspectionCommand command, std::optional<uint32_t> id = {});
  void drawReviewInspectionFileDialog();
  void drawReviewInspectionMeasurementChoice(const char *id, std::optional<uint32_t> &measurementId, bool allowNone);
  void drawComponentAlignment(const GuiPanelBounds &workArea);
  void drawExplodedAssembly(const GuiPanelBounds &workArea);
  void drawExplodedAssemblyRules();
  void drawExplodedAssemblyViews();
  void queueExplodedAssemblyRequest(ExplodedAssemblyRequest request);
  void drawAssemblyParts(const GuiPanelBounds &workArea);
  void drawAssemblyPartsTable();
  bool drawAssemblyPartsRow(const AssemblyPartsRowUi &row, const std::optional<std::string> &scope,
                            uint32_t depth, bool branch, bool reveal);
  void drawAssemblyPartsExportDialog();
  void queueAssemblyPartsRequest(AssemblyPartsRequest request);
  static constexpr char kExplosionMeasurementNote[] =
      "Source-space dimensions. Set explosion to zero to measure the assembled model.";
  void openReviewRecoveryCenter(bool refresh = false);
  void drawReviewRecoveryCenter(const GuiPanelBounds &workArea);

  void initializeVulkanBackend(RenderingPassHandle renderPass, uint32_t imageCount);

  struct VulkanBackendContext {
    VkInstance instance{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkPhysicalDevice physicalDevice{VK_NULL_HANDLE};
    VkQueue graphicsQueue{VK_NULL_HANDLE};
    uint32_t graphicsQueueFamily{};
  } vulkanBackendContext_{};
  VkDescriptorPool descriptorPool_{VK_NULL_HANDLE};
  VkFormat swapchainColorFormat_{VK_FORMAT_UNDEFINED};
  uint32_t swapchainImageCount_{};
  uint64_t swapchainRenderingGeneration_{};
  bool initialized_{false};
  bool imguiFrameOpen_{false};
  std::string editorLayoutFilename_;
  bool showGeometryOverlay_{false};
  bool showLightGizmos_{true};
  bool showNormalDiagCube_{false};
  bool wireframeSupported_{false};
  bool wireframeRasterModeSupported_{false};
  bool wireframeWideLineSupported_{false};
  bool lineListWideLinesSupported_{false};
  GBufferViewMode gBufferViewMode_{GBufferViewMode::Lit};
  SceneViewportMode sceneViewportMode_{SceneViewportMode::Editor};
  WireframeSettings wireframeSettings_{};
  container::gpu::NormalValidationSettings normalValidationSettings_{};
  std::string modelPathInput_{};
  struct FolderModel {
    std::string path, label, searchKey;
  };
  struct FolderModels {
    std::vector<FolderModel> files;
    size_t skipped{};
    bool truncated{};
  };
  void chooseModelFolder();
  void requestModelFolderScan(std::filesystem::path folder);
  void drawModelFolderBrowser(std::string_view activeModelPath);
  [[nodiscard]] std::optional<std::string> chooseModelFile();
  bool modelFolderVisible_{};
  std::filesystem::path modelFolder_;
  std::optional<std::filesystem::path> pendingModelFolder_;
  std::stop_source modelFolderScanStop_;
  std::future<FolderModels> modelFolderScan_;
  FolderModels modelFolderContents_;
  std::string modelFolderInput_, modelFolderFilter_, modelFolderError_;
  std::vector<size_t> filteredFolderModels_;
  size_t selectedFolderModel_{std::numeric_limits<size_t>::max()};
  bool folderFilterDirty_{};
  std::string mergeModelPathInput_{};
  std::string mergeParentNameInput_{"Imported scene"};
  std::string mergeModelFilter_{};
  std::string mergeError_{};
  int selectedMergeSampleIndex_{-1};
  bool mergeUseDefaultScene_{true};
  int mergeSceneIndex_{0};
  std::string defaultModelPath_{};
  std::vector<SampleModelOption> sampleModelOptions_;
  std::string sampleModelFilter_{};
  int selectedSampleModelIndex_{-1};
  int importScaleIndex_{0};
  float importScale_{1.0f};
  std::string statusMessage_{};
  std::string environmentStatus_{};
  std::string environmentPathInput_;
  std::string pendingEnvironmentPath_;
  container::renderer::SkySettings skyDraft_{.mode = container::renderer::SkyMode::Plain};
  std::optional<container::renderer::SkySettings> pendingSky_;
  bool pendingAuthoredSky_{false};
  std::string skyPresetPath_{"sky.json"};
  std::string skyPresetMessage_;
  bool environmentLoading_{false};
  std::vector<uint32_t> msaaSampleOptions_{1u};
  uint32_t msaaSamples_{1u};
  std::optional<uint32_t> pendingMsaaSamples_{};
  std::vector<RenderEngineOption> renderEngineOptions_{};
  bool nativeRayPipelineCompiling_{};
  bool gaussianSplatsAvailable_{};
  container::renderer::GaussianSplatFootprintFilter gaussianSplatFilter_{};
  std::string referencePathStatus_;
  container::renderer::ReferencePathDisplayMode referencePathDisplay_{};
  container::renderer::ReferenceRestirMode referenceRestirMode_{};
  container::renderer::ReferencePathLensSettings referencePathLens_{};
  float referenceFireflyClamp_{};
  bool referenceAutofocusRequested_{};
  container::renderer::ReferenceGroundSettings referenceGround_{};
  container::renderer::ReferenceOidnSettings referenceOidn_{};
  container::renderer::RenderTechniqueId activeRenderEngine_{};
  std::optional<container::renderer::RenderTechniqueId>
      pendingRenderEngineChange_{};
  std::optional<ModelLoadRequest> pendingModelLoadRequest_{};
  std::optional<bool> sceneControlsVisible_;
  bool rendererTelemetryVisible_{};
  bool rendererDiagnosticsFocusRequested_{};
  uint32_t rendererDiagnosticsLastDockId_{};
  std::optional<RendererDiagnosticsWindowAction> rendererDiagnosticsWindowAction_{};
  std::optional<RendererDiagnosticsPlacement> rendererDiagnosticsExpandedFrom_{};
  RendererDiagnosticsTab rendererDiagnosticsTab_{RendererDiagnosticsTab::Overview};
  std::optional<RendererDiagnosticsTab> requestedRendererDiagnosticsTab_{};
  std::optional<GuiRendererTelemetryView> rendererDiagnosticsPausedTiming_{};
  bool rendererDiagnosticsSaveRequested_{};
  bool rendererDiagnosticsIncludeLogWarnings_{};
  std::string rendererDiagnosticsReportDraft_{};
  std::string rendererDiagnosticsReportError_{};
  int rendererDiagnosticsPassFilter_{0};
  std::string rendererDiagnosticsPassSearch_{};
  log::RendererDiagnosticsLogSnapshot rendererDiagnosticsLogs_{};
  struct RendererDiagnosticsLogGroup { size_t first{}, last{}; };
  std::vector<size_t> rendererDiagnosticsLogMatches_{};
  std::vector<RendererDiagnosticsLogGroup> rendererDiagnosticsLogGroups_{};
  std::vector<std::string> rendererDiagnosticsLogSources_{};
  std::string rendererDiagnosticsLogSearch_{};
  std::optional<std::string> rendererDiagnosticsLogSourceFilter_{};
  uint64_t rendererDiagnosticsLogSelection_{};
  int rendererDiagnosticsLogSeverity_{};
  bool rendererDiagnosticsLogJumpRequested_{};
  bool rendererDiagnosticsLogFollow_{true};
  bool rendererDiagnosticsLogGroupRepeats_{true};
  std::string rendererDiagnosticsSelectedPassName_{};
  std::optional<uint32_t> rendererDiagnosticsSelectedPassId_{};
  ControlsSection pendingEditorSection_{ControlsSection::None};
  bool pendingKeyboardFileMenu_{}, pendingKeyboardViewportFocus_{};
  bool pendingOpenModel_{}, pendingMergeModel_{}, pendingSaveAs_{}, pendingImageExport_{};
  std::string modelOpenPathDraft_{};
  GuiRenderTechniqueDebugState renderTechniqueDebugState_{};
  PhysicsPanelState physicsPanelState_{};
  PhysicsPanelOptions physicsPanelOptions_{};
  uint32_t cullStatsTotal_{0};
  uint32_t cullStatsFrustum_{0};
  uint32_t cullStatsOcclusion_{0};
  container::gpu::LightCullingStats lightCullingStats_{};
  GuiRendererTelemetryView rendererTelemetry_{};
  GuiRendererDiagnosticsSession rendererDiagnosticsSession_{};
  struct RendererWindowObservation {
    std::string mode, visibility, monitor, contentScale, uiScale;
    const void *monitorIdentity{};
  };
  struct RendererSwapchainObservation {
    uint64_t generation{};
    uint32_t width{}, height{};
    int32_t presentMode{}, format{}, colorSpace{};
    bool operator==(const RendererSwapchainObservation &) const = default;
  };
  struct RendererPresentationChange {
    std::string frame, title, detail;
  };
  std::optional<RendererWindowObservation> rendererWindowObservation_;
  std::optional<RendererSwapchainObservation> rendererSwapchainObservation_;
  std::optional<RendererSwapchainObservation> rendererSwapchainResizeStart_;
  std::vector<RendererPresentationChange> rendererPresentationChanges_;
  double rendererWindowNextSample_{};
  double rendererSwapchainLastResize_{};
  container::renderer::AssetStreamingOverlay assetStreamingOverlay_{};
  container::renderer::AssetStreamingSummary assetStreamingSummary_{};
  bool assetStreamingDetailsOpen_{};
  const container::renderer::GpuHardwareMonitor* gpuHardwareMonitor_{};
  container::gpu::LightingSettings lightingSettings_{};
  bool openVdbVolumeLoaded_{false};
  std::unique_ptr<OpenVdbAuthoringPanel> openVdbAuthoring_;
  std::unique_ptr<detail::GltfXmpInspector> gltfXmpInspector_;
  bool openVdbHasTemperature_{false};
  container::renderer::OpenVdbVolumeSettings openVdbVolumeSettings_{};
  std::string openVdbVolumeSource_{};
  OpenVdbSequenceControls openVdbSequence_{};
  std::optional<uint32_t> pendingOpenVdbSequenceSeek_{};
  std::string ltcStatus_{};
  container::gpu::ShadowSettings shadowSettings_{};
  container::renderer::RayShadowSettings rayShadowSettings_{};
  bool rayShadowSupported_{false};
  std::string rayShadowStatus_{};
  container::renderer::VolumetricFogSettings volumetricFogSettings_{};
  std::string volumetricFogStatus_{};
  container::renderer::DdgiSettings ddgiSettings_{};
  GuiDdgiRuntimeState ddgiRuntime_{};
  container::renderer::DdgiProbeVolumeDesc ddgiVolumeDraft_{};
  uint32_t ddgiSelectedVolume_{0};
  uint32_t ddgiRaysPerProbeDraft_{128};
  bool ddgiVolumeDraftDirty_{false};
  std::string ddgiControlError_{};
  uint32_t ddgiFitProbeBudget_{2048};
  std::optional<uint32_t> pendingDdgiSceneFit_{};
  std::optional<uint32_t> pendingDdgiDetailFit_{};
  uint32_t ddgiDetailProbeBudget_{512};
  uint32_t ddgiRoomPlanProbeBudget_{512};
  std::optional<DdgiRoomPlanRequest> ddgiRoomPlanRequest_;
  DdgiRoomPlanUiState ddgiRoomPlanUi_;
  std::string ddgiFitStatus_{};
  std::optional<DdgiPresetAction> pendingDdgiPreset_{};
  std::string ddgiPresetPath_{}, ddgiPresetStatus_{};
  bool freezeCulling_{false};
  bool bloomEnabled_{true};
  float bloomThreshold_{1.0f};
  float bloomKnee_{0.1f};
  float bloomIntensity_{0.3f};
  float bloomRadius_{1.0f};
  container::gpu::ExposureSettings exposureSettings_{};
  container::renderer::DisplayGrade displayGrade_{};
  std::string displayGradePath_{"display-grade.json"};
  std::string displayGradeMessage_;
  std::vector<RenderPassToggle> renderPassToggles_;
  BimFilterState bimFilterState_{};
  BimPhaseTimelineUiState bimPhaseTimelineUiState_{};
  BimConstructionScheduleUiState bimConstructionScheduleUiState_;
  BimTakeoffUiState bimTakeoffState_;
  std::optional<BimTakeoffCommand> bimTakeoffCommand_;
  util::BimTakeoffDefinition bimTakeoffDraft_;
  bool bimTakeoffVisible_{}, bimTakeoffFocus_{};
  std::string bimTakeoffGroup_, bimTakeoffExportBase_, bimTakeoffError_;
  BimConstructionScheduleUiRequests bimConstructionScheduleUiRequests_;
  std::string bimConstructionScheduleImportPath_, bimConstructionSchedulePickerError_;
  std::string selectedBimConstructionScheduleTask_;
  bool clearBcfVisibilityRequested_{false};
  BimFloorPlanOverlayState bimFloorPlanOverlayState_{};
  container::renderer::BimServiceRouteOverlaySettings bimServiceRouteOverlaySettings_{};
  BimElevationViewState bimElevationViewState_{};
  BimElevationTechnicalStyle appliedBimElevationStyle_{
      BimElevationTechnicalStyle::Shaded};
  std::optional<BimElevationViewRequest> bimElevationViewRequest_{};
  BimDrawingExportUiState bimDrawingExportUiState_{};
  BimLayerVisibilityState bimLayerVisibilityState_{};
  std::string bimQuickFilterSearch_{};
  std::string bimPropertySearch_{};
  std::string bimRelationshipSearch_{};
  std::string bimElementSearch_{};
  size_t bimElementSearchResult_{0};
  BimElementSearchCache bimElementSearchCache_{};
  BimRelationshipBrowserCache bimRelationshipBrowserCache_{};
  container::renderer::BimSpatialHierarchyRows bimSpatialHierarchyRows_{};
  std::string bimSpatialHierarchySearch_{};
  container::renderer::BimSemanticColorMode bimSemanticColorMode_{};
  SectionPlaneState sectionPlaneState_{};
  BimBoxClipUiState bimBoxClipState_{};
  int sectionPlaneAxis_{1};
  int selectedBimStoreyRangeIndex_{-1};
  std::string bimSelectionSetNameInput_{"Selection Set"};
  std::vector<BimSelectionSetState> bimSelectionSets_{};
  std::string bimSelectionSetFederationKey_;
  int selectedBimSelectionSetIndex_{-1};
  uint32_t nextBimSelectionSetId_{1};
  using BimHardClashGroupChoice =
      std::variant<std::monostate, std::string, uint32_t>;
  const void *bimHardClashMetadataSource_{};
  uint64_t bimHardClashMetadataRevision_{};
  BimHardClashGroupChoice bimHardClashFirstGroup_, bimHardClashSecondGroup_;
  bool bimHardClashClearanceMode_{};
  double bimHardClashMinimumClearanceMm_{50.0};
  BimHardClashUiState bimHardClashState_{};
  std::shared_ptr<const CoordinationChecks> coordinationChecks_;
  std::optional<BimCoordinationCommand> coordinationCommand_;
  bool coordinationVisible_{}, coordinationFocus_{}, coordinationDirty_{};
  std::string coordinationId_, coordinationLiveId_, coordinationName_, coordinationNewName_;
  std::string coordinationNote_, coordinationReportPath_, coordinationTopicPath_;
  std::optional<size_t> coordinationSelection_;
  int coordinationLifecycleFilter_{}, coordinationReviewFilter_{}, coordinationDisposition_{};
  std::optional<size_t> bimHardClashSelectedRow_{};
  std::optional<BimHardClashRunRequest> bimHardClashRunRequest_{};
  bool bimHardClashCancelRequest_{};
  std::optional<size_t> bimHardClashSelectRequest_{};
  std::optional<BimHardClashSaveViewpointRequest> bimHardClashSaveViewpointRequest_{};
  std::optional<container::renderer::BimSunHoursSettings> bimSunHoursDraft_{};
  BimSunHoursUiState bimSunHoursState_{};
  std::optional<container::renderer::BimSunHoursSettings> bimSunHoursRunRequest_{};
  bool bimSunHoursCancelRequest_{};
  std::optional<std::string> bimSunHoursExportRequest_{};
  std::string bimSunHoursCsvPath_{"bim-sun-hours.csv"};
  std::optional<size_t> bimSunHoursSelectedCell_{};
  bool bimSunHoursViewportVisible_{true};
  std::vector<std::unique_ptr<bcf::BcfVisualizationInfo>> storedViewpoints_{};
  const bcf::BcfVisualizationInfo *activeStandaloneBcfViewpoint_{nullptr};
  int selectedViewpointSnapshotIndex_{-1};
  uint32_t nextViewpointSnapshotId_{1};
  std::string bcfViewpointPath_{"container-viewpoint.bcfv"};
  std::string bcfTopicFolderPath_{"container-bcf-topic"};
  std::string bcfTopicArchivePath_{"container-topic.bcfzip"};
  std::string bcfTopicTitleInput_{"BIM issue"};
  std::string bcfTopicStatusInput_{"Open"};
  std::string bcfTopicPriorityInput_{};
  std::string bcfTopicLabelsInput_{};
  std::string bcfTopicCommentInput_{};
  std::vector<BcfTopicArchiveEntryState> bcfTopicArchiveEntries_{};
  std::unique_ptr<BcfArchiveMergePanel> bcfArchiveMerge_{};
  bool bcfArchiveMergeVisible_{false};
  bool bcfArchiveMergeFocus_{false};
  std::vector<container::renderer::BimCoordinationOverlayIssuePin>
      bcfIssueOverlayPins_{};
  int selectedBcfTopicArchiveIndex_{-1};
  uint32_t nextBcfTopicArchiveId_{1};
  BimRevisionCompareUiState bimRevisionCompareUiState_;
  BimRevisionCompareUiRequests bimRevisionCompareUiRequests_;
  double bimRevisionToleranceMm_{1.0};
  std::string bimRevisionPropertySet_;
  std::string bimRevisionExportPath_{"bim-revision-comparison.json"};
  std::string bimRevisionPickerError_;
  BimIdsValidationUiState bimIdsValidationUiState_;
  BimIdsValidationUiRequests bimIdsValidationUiRequests_;
  std::string bimIdsPathInput_, bimIdsPickerError_, bimIdsFindingsSearch_;
  std::string bimIdsJsonPath_{"ids-validation.json"};
  std::string bimIdsBcfPath_{"ids-finding.bcfv"};
  int bimIdsStatusFilter_{};
  bool bimIdsMatchesDirty_{true};
  std::vector<size_t> bimIdsMatches_;
  IfcSourcesUiState ifcSourcesUiState_;
  struct IfcSectionGeologyPanelState;
  std::shared_ptr<IfcSectionGeologyPanelState> ifcSectionGeologyPanel_;
  struct IfcEarthworksPanelState;
  std::shared_ptr<IfcEarthworksPanelState> ifcEarthworksPanel_;
  std::optional<IfcSourcesRequest> ifcSourcesRequest_;
  bool ifcSourcesVisible_{}, ifcSourcesFocus_{};
  std::string selectedIfcSourceKey_, ifcAddPath_, ifcSourceName_, ifcSourcesPickerError_;
  std::string ifcRelinkPath_, ifcRelinkPickerError_;
  std::string ifcWorkspacePath_{"workspace.vsrfederation"};
  std::array<double, 3> ifcTranslationMetres_{}, ifcRotationDegrees_{};
  double ifcMetresPerSourceUnit_{};
  bool ifcDeclareUnits_{}, ifcRotationEdited_{};
  util::SiteFrame ifcSiteFrameDraft_;
  std::optional<util::SiteFrame> ifcSiteFramePending_;
  uint64_t ifcSiteFramePendingGeneration_{};
  util::SiteLayer ifcSiteLayerDraft_;
  struct IfcSiteHeightConversionDraft {
    std::optional<util::SiteVerticalConversion> applied;
    util::SiteVerticalConversion value;
  };
  std::unordered_map<std::string, IfcSiteHeightConversionDraft> ifcSiteHeightConversionDrafts_;
  std::string ifcSiteLayerPath_;
  std::string ifcNeuralCapturePath_, ifcNeuralCapturePickerError_;
  std::unordered_map<std::string, util::SiteNeuralCapturePlacement> ifcRadiancePlacementDrafts_;
  std::unordered_map<std::string, std::vector<util::SiteNeuralCaptureExclusionRegion>> ifcNeuralExclusionDrafts_;
  std::string ifcSiteCheckLayerKey_;
  util::SiteCheckPoint ifcSiteCheckDraft_;
  bool ifcSiteCheckUsePick_{};
  util::SiteSection ifcSiteSectionDraft_;
  std::optional<util::SiteSection> ifcSiteSectionDraftApplied_;
  bool ifcSiteSectionShowTerrain_{true}, ifcSiteSectionShowIfc_{true};
  bool ifcSiteSectionShowSurvey_{true}, ifcSiteSectionShowDeviation_{true};
  std::string ifcSiteSectionExportPath_, ifcSiteSectionExportError_;
  uint32_t ifcSiteSectionSurveySample_{};
  std::optional<uint32_t> ifcSiteSectionSelectedSample_;
  struct IfcSiteMapPanelState;
  std::shared_ptr<IfcSiteMapPanelState> ifcSiteMapPanel_;
  bool ifcSiteMapVisible_{};
  struct SurveyRegistrationPanelState;
  std::shared_ptr<SurveyRegistrationPanelState> surveyRegistrationPanel_;
  bool surveyRegistrationVisible_{};
  struct IfcTerrainLayerDraft {
    std::string key;
    std::optional<util::SiteTerrainSettings> applied;
    util::SiteTerrainSettings settings;
    std::string exportPath;
  };
  std::vector<IfcTerrainLayerDraft> ifcTerrainLayerDrafts_;
  std::string ifcTerrainPickerError_;
  SceneHierarchyParentCandidateCacheState sceneHierarchyParentCandidateCache_{};
  SceneHierarchyCache sceneHierarchyCache_{};
  SceneHierarchyRowPopupState sceneHierarchyRowPopup_{};
  SceneNodeAuthoringUiState sceneNodeAuthoringUi_{};
  SceneNodeInlineRenameUiState sceneNodeInlineRename_{};
  uint64_t sceneNodeInlineRenameSession_{};
  std::optional<SceneNodeAuthoringRequest> sceneNodeAuthoringRequest_{};
  MaterialInspectorSnapshot materialInspector_{};
  LightEditControls lightEditControls_{};
  std::vector<QueuedMaterialEdit> materialEditRequests_{};
  std::optional<MaterialBindingSelectionRequest> materialBindingSelectionRequest_{};
  std::optional<MaterialBindingOperationRequest> materialBindingOperationRequest_{};
  std::optional<QueuedMaterialTextureEdit> materialTextureEditRequest_{};
  std::optional<MaterialCatalogSelectionRequest> materialCatalogSelectionRequest_{};
  std::optional<MaterialRetirementRequest> materialRetirementRequest_{};
  ResourceCatalogSnapshot resourceCatalog_{};
  std::optional<ResourceCatalogSelectionRequest> resourceCatalogSelectionRequest_{};
  std::optional<ResourceRetirementRequest> resourceRetirementRequest_{};
  std::string resourceCatalogUiError_;
  [[nodiscard]] bool resourceCatalogActionPending() const noexcept {
    return resourceCatalogSelectionRequest_.has_value() || resourceRetirementRequest_.has_value();
  }
  struct MaterialTextureDraft {
    bool initialized{}, mappingDirty{}, samplerDirty{};
    uint64_t resourceRevision{};
    int32_t authoredTexture{-1}, evaluatedTexture{-1};
    std::string path;
    std::optional<uint32_t> sourceTexture;
    uint32_t texCoord{}, channel{4};
    std::array<double,2> offset{0.,0.}, scale{1.,1.};
    double rotation{};
    container::material::MaterialTextureSamplerDescription sampler;
  };
  std::array<MaterialTextureDraft,size_t(container::geometry::gltf::GltfMaterialTextureSlot::Count)> materialTextureDrafts_{};
  std::optional<std::pair<int32_t,uint32_t>> materialAssignmentDraft_{};
  std::optional<container::geometry::gltf::GltfMaterialProperty> materialDraftProperty_{};
  std::array<double,4> materialNumericDraft_{};
  uint64_t nextMaterialGesture_{1}, materialGesture_{};
  std::array<char,4097> materialNameDraft_{};
  std::string materialInspectorError_;
  bool materialNameActive_{}, materialNameEdited_{};
  size_t sceneHierarchySubmittedRows_{0};
  BimLodStreamingUiState bimLodStreamingUiState_{};
  BimClipCapHatchingUiState bimClipCapHatchingUiState_{};
  std::string bimMeasurementModelPath_{};
  float bimMeasurementEffectiveImportScale_{1.0f};
  size_t bimMeasurementObjectCount_{0};
  BimMeasurementSnapUiState bimMeasurementSnapState_{};
  BimMeasurementPointState bimMeasurementPointA_{};
  BimMeasurementPointState bimMeasurementPointB_{};
  BimMeasurementPointState bimMeasurementPointC_{};
  std::vector<BimMeasurementAnnotationState> bimMeasurementAnnotations_{};
  uint32_t nextBimMeasurementAnnotationId_{1};
  int selectedBimMeasurementAnnotationIndex_{-1};
  bool measurementsVisible_{false};
  bool measurementsFocusRequested_{false};
  bool measurementsKeyboardEntryRequested_{};
  MeasurementFocus measurementFocus_{MeasurementFocus::None};
  bool measureToolWasActive_{false};
  ComponentAlignmentUiState componentAlignmentState_;
  std::optional<ComponentAlignmentRequest> componentAlignmentRequest_;
  renderer::MeasurementDisplayUnit componentAlignmentDisplayUnit_{renderer::MeasurementDisplayUnit::Millimeters};
  bool componentAlignmentVisible_{}, componentAlignmentFocus_{};
  ExplodedAssemblyUiState explodedAssemblyUiState_;
  std::optional<ExplodedAssemblyRequest> explodedAssemblyRequest_;
  std::optional<ExplodedAssemblyRuleUi> explodedAssemblyRuleDraft_;
  std::string explodedAssemblyViewChoice_, explodedAssemblyViewName_;
  std::optional<ExplodedAssemblyRequest> explodedAssemblyConfirmation_;
  bool explodedAssemblyVisible_{}, explodedAssemblyFocus_{};
  AssemblyPartsUiState assemblyPartsUiState_;
  std::optional<AssemblyPartsRequest> assemblyPartsRequest_;
  std::string assemblyPartsMappingId_, assemblyPartsExportPath_, assemblyPartsExportError_;
  int assemblyPartsSort_{};
  bool assemblyPartsVisible_{}, assemblyPartsFocus_{}, assemblyPartsHierarchical_{}, assemblyPartsRevealSelection_{};
  struct CameraPlacementCalibrationDraft {
    std::size_t candidateIndex{};
    std::string sourceName;
    robotics::SensorCameraSettings sourceCalibration;
    std::string name;
    robotics::SensorCameraSettings calibration;
  };
  std::optional<CameraPlacementCalibrationDraft> cameraPlacementCalibration_;
  struct CameraPlacementSurfaceDateDraft {
    std::string layerKey, sourceDate, date;
  };
  std::optional<CameraPlacementSurfaceDateDraft> cameraPlacementSurfaceDate_;
  struct CameraPlacementTargetRule {
    double weight{}, minimumPixelsPerMetre{}, requiredPercent{};
    uint32_t requiredViews{};
    bool operator==(const CameraPlacementTargetRule&) const = default;
  };
  struct CameraPlacementTargetDraft {
    uint32_t instanceId{};
    CameraPlacementTargetRule source, values;
  };
  std::optional<CameraPlacementTargetDraft> cameraPlacementTargetDraft_;
  std::string cameraPlacementTargetSearch_;
  std::string cameraPlacementLabelsPath_, cameraPlacementRecipePath_, cameraPlacementSensorPath_;
  std::string cameraPlacementLayoutFolder_;
  bool cameraPlacementVisible_{}, cameraPlacementFocus_{};
  bool photoRegistrationVisible_{}, photoRegistrationFocus_{}, photoRegistrationCheckOnly_{};
  float photoRegistrationZoom_{1.0f}, photoRegistrationWipe_{0.5f};
  uint64_t photoRegistrationImageGeneration_{};
  std::optional<robotics::SensorCameraSettings> photoRegistrationCalibration_;
  std::optional<glm::dvec2> photoRegistrationPendingPixel_;
  std::string photoRegistrationPhotoPath_, photoRegistrationDocumentPath_, photoRegistrationPickerError_;
  bool datasetRecipeVisible_{}, datasetRecipeFocused_{}, datasetRecipeFocusRequested_{};
  DatasetRecipeState datasetRecipeState_;
  std::optional<DatasetRecipeRequest> datasetRecipeRequest_;
  std::shared_ptr<DatasetRecipePanelState> datasetRecipePanel_;
  bool captureJobsVisible_{}, captureJobsFocus_{}, datasetReviewVisible_{}, datasetReviewFocus_{};
  DatasetCaptureState datasetCaptureState_;
  VideoPlayerControls videoPlayer_;
  bool videoExportVisible_{}, videoExportFocus_{};
  bool liveCamerasVisible_{}, liveCamerasFocus_{};
  std::vector<DatasetCaptureRequest> datasetCaptureRequests_;
  std::shared_ptr<DatasetCapturePanelState> datasetCapturePanel_;
  struct A2uiReplayPanelState;
  std::shared_ptr<A2uiReplayPanelState> a2uiReplayPanel_;
  GpuTimingTool gpuTimingTool_;
  AssistantLightEditTool assistantLightEditTool_;
  bool assistantSurfacesVisible_{}, assistantSurfacesFocus_{};
  bool bimEquipmentVisible_{}, bimEquipmentFocus_{};
  BimEquipmentState bimEquipmentState_;
  std::vector<BimEquipmentRequest> bimEquipmentRequests_;
  std::shared_ptr<BimEquipmentPanelState> bimEquipmentPanel_;
  std::optional<AssemblyPartsCommand> assemblyPartsModal_;
  bool assemblyPartsOpenModal_{}, assemblyPartsReplaceExport_{};
  std::optional<ViewportTool> measurementToolChange_{};
  container::renderer::MeasurementSnapKind measureSnapMode_{
      container::renderer::MeasurementSnapKind::HitPoint};
  renderer::MeasurementSnapKind measurementCircleSnapMode_{renderer::MeasurementSnapKind::Vertex};
  float measureSnapRadiusPixels_{12.0f};
  std::optional<double> measurementSceneScale_{};
  std::optional<double> declaredMeasurementScale_{};
  double measurementScaleInput_{1.0};
  std::optional<MeasurementCandidate> measurementCandidate_{};
  MeasurementMode measurementMode_{MeasurementMode::TwoPoint};
  SurfaceSelectionControls surfaceSelectionControls_{};
  SurfaceSelectionSummary surfaceSelectionSummary_{};
  std::vector<MeasurementCircleBoundary> measurementCircleBoundaries_;
  std::string measurementCircleBoundaryDiagnostic_;
  size_t selectedMeasurementCircleBoundary_{};
  std::optional<double> measurementCircleBoundaryDeclaredScale_;
  std::optional<uint32_t> circleBoundaryRebindId_;
  MeasurementThicknessControls measurementThicknessControls_;
  std::optional<MeasurementThicknessPreview> measurementThicknessPreview_;
  std::optional<MeasurementBoxSummary> measurementBoxSummary_{};
  bool measurementBoxResultStale_{};
  std::optional<SurfaceSelectionAction> surfaceSelectionAction_{};
  std::optional<SurfaceMeasurementAnnotationRequest> surfaceAnnotationRequest_;
  std::optional<uint32_t> surfaceAnnotationRebindId_;
  std::optional<uint32_t> surfaceAnnotationSelectionRequest_;
  container::renderer::MeasurementAreaPlane surfaceProjection_{
      container::renderer::MeasurementAreaPlane::AsDrawn};
  PlanarMeasurementOutline planarOutline_{};
  std::vector<PlanarMeasurementOutline> planarHistory_;
  std::optional<PlanarAreaDraftSnapshot> planarAreaBeforeAnnotationEdit_{};
  std::optional<size_t> planarSelectedVertex_{};
  std::optional<size_t> planarMovingVertex_{};
  glm::dvec3 planarNumericAppend_{0.0};
  glm::dvec3 planarNumericEdit_{0.0};
  mutable std::optional<container::renderer::PlanarAreaResult> planarResult_{};
  container::renderer::MeasurementDisplayUnit measurementDisplayUnit_{
      container::renderer::MeasurementDisplayUnit::Meters};
  std::vector<MeasurementAnchor> measurementPoints_{};
  std::optional<size_t> measurementMovingAnchor_{};
  std::optional<size_t> measurementSelectedAnchor_{};
  glm::dvec3 measurementNumericAppend_{0.0};
  glm::dvec3 measurementNumericEdit_{0.0};
  std::optional<size_t> measurementEditingIndex_{};
  bool measurementEditObservationChanged_{};
  std::optional<double> measurementEditDeclaredScale_{};
  container::renderer::MeasurementDisplayUnit measurementEditDisplayUnit_{
      container::renderer::MeasurementDisplayUnit::Meters};
  double measurementEditScaleInput_{1.0};
  std::vector<SavedMeasurement> savedMeasurements_{};
  std::vector<std::vector<SavedMeasurement>> measurementAnnotationUndo_, measurementAnnotationRedo_;
  uint64_t measurementAnnotationRevision_{};
  uint64_t nextMeasurementId_{1}, reservedMeasurementIdFloor_{1};
  std::optional<size_t> selectedMeasurement_{};
  std::optional<uint32_t> measurementAnnotationNameId_{};
  std::string measurementAnnotationNameInput_, measurementCsvPath_{"measurements.csv"};
  std::optional<std::string> measurementCsvExportRequest_{};
  bool viewportNavFreeRotateActive_{false};
  bool viewportNavPanActive_{false};
};

} // namespace container::ui
