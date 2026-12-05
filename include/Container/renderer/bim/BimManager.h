#pragma once

#include "Container/utility/ComputePipeline.h"

#include "Container/common/CommonVulkan.h"
#include "Container/geometry/ImportReport.h"
#include "Container/geometry/DotBimLoader.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/geometry/GeometryLodSelection.h"
#include "Container/geometry/Vertex.h"
#include "Container/renderer/bim/BimCoordinationOverlay.h"
#include "Container/renderer/bim/BimDrawingExport.h"
#include "Container/renderer/bim/BimFloorPlanOverlayData.h"
#include "Container/renderer/bim/BimRelationshipGraph.h"
#include "Container/renderer/bim/BimMetadata.h"
#include "Container/geometry/GeometryLod.h"
#include "Container/renderer/bim/BimObjectTransforms.h"
#include "Container/renderer/bim/BimSectionCapBuilder.h"
#include "Container/renderer/bim/BimSemanticColorMode.h"
#include "Container/renderer/bim/BimServiceRouteDrawData.h"
#include "Container/renderer/bim/BimServiceRouteOverlay.h"
#include "Container/renderer/bim/BimSpatialHierarchy.h"
#include "Container/renderer/debug/DebugOverlayRenderer.h"
#include "Container/robotics/SensorAppearance.h"
#include "Container/scene/SceneProvider.h"
#include "Container/utility/GeometryUploadBatch.h"
#include "Container/utility/DerivedAssetCache.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/VulkanMemoryManager.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace container::gpu {
class AllocationManager;
class PipelineManager;
class VulkanDevice;
struct AllocatedBuffer;
} // namespace container::gpu

namespace container::geometry::dotbim {
struct Model;
} // namespace container::geometry::dotbim
namespace container::geometry::vdb { struct ImportOptions; }

namespace container::robotics {
struct BimSensorLabelMap;
}

namespace container::scene {
class SceneManager;
} // namespace container::scene

namespace container::renderer {

class BimDrawFilterState;
class BimMetadataCatalog;
class BimMetadataIndex;
class BimStatisticsCache;
struct BimDrawFilterStateInputs;
struct BimFrameMeshDrawLists;
struct MeasurementRegionFace;
struct MeasurementSurfaceHit;
struct MeasurementSourceFace;
struct MeasurementSurfaceTriangle;

struct BimDerivedCacheReport {
  util::DerivedAssetCacheStatus status{util::DerivedAssetCacheStatus::Disabled};
  uint64_t bytesRead{};
  uint64_t bytesWritten{};
  double elapsedMs{};
  std::filesystem::path file;
  std::string key;
};

struct BimGeometryLodDrawInfo {
  uint32_t level{};
  uint32_t levelCount{};
  uint32_t sourceFirstIndex{};
  uint32_t sourceIndexCount{};
  uint32_t firstIndex{};
  uint32_t indexCount{};
};

struct BimGeometryLodStats {
  uint64_t baseTriangles{};
  uint64_t triangles{};
  VkDeviceSize extraIndexBytes{};
  std::vector<uint64_t> levels{0u};
  bool opaqueCompactionReady{};
  bool viewportFrustumReady{};
  bool viewportOcclusionReady{};
};

struct BimPickHit {
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
  float distance{std::numeric_limits<float>::max()};
  float depth{0.0f};
  glm::vec3 worldPosition{0.0f};
  bool hasWorldPosition{false};
  bool hit{false};
};

struct BimServiceRouteObjectInfo {
  geometry::dotbim::ServiceRouteDiscipline discipline{};
  bool authoredCenterline{false};
};

struct BimServiceRouteStatistics {
  std::array<size_t, 2> authoredOccurrences{};
  std::array<size_t, 2> missingCenterlineOccurrences{};
};

struct BimCoordinationMarkerDrawData {
  container::gpu::BufferSlice vertexSlice{};
  container::gpu::BufferSlice indexSlice{};
  VkIndexType indexType{VK_INDEX_TYPE_UINT32};
  std::vector<DrawCommand> issuePinDrawCommands{};
  std::vector<DrawCommand> clashDrawCommands{};

  [[nodiscard]] bool valid() const {
    return vertexSlice.buffer != VK_NULL_HANDLE &&
           indexSlice.buffer != VK_NULL_HANDLE &&
           (!issuePinDrawCommands.empty() || !clashDrawCommands.empty());
  }
};

struct BimSectionPlaneVisualDrawData {
  container::gpu::BufferSlice vertexSlice{};
  container::gpu::BufferSlice indexSlice{};
  VkIndexType indexType{VK_INDEX_TYPE_UINT32};
  std::vector<DrawCommand> drawCommands{};

  [[nodiscard]] bool valid() const {
    return vertexSlice.buffer != VK_NULL_HANDLE &&
           indexSlice.buffer != VK_NULL_HANDLE && !drawCommands.empty();
  }
};

namespace detail {
[[nodiscard]] size_t bimCoordinationMarkerGeometrySignatureForTesting(
    const BimCoordinationOverlayResult &overlay, float markerRadius,
    uint64_t objectDataRevision);

[[nodiscard]] size_t bimSectionPlaneVisualGeometrySignatureForTesting(
    const glm::vec4 &plane, float size, const glm::vec3 &color,
    uint64_t objectDataRevision);
} // namespace detail

struct BimStoreyRange {
  std::string label{};
  float minElevation{0.0f};
  float maxElevation{0.0f};
  size_t objectCount{0};
  std::string storeyId{};
};

struct BimStoreySelectionView {
  std::string_view label{};
  std::string_view id{};
};

struct BimModelUnitMetadata {
  bool hasSourceUnits{false};
  std::string sourceUnits{};
  bool hasMetersPerUnit{false};
  float metersPerUnit{1.0f};
  bool hasImportScale{false};
  float importScale{1.0f};
  bool hasEffectiveImportScale{false};
  float effectiveImportScale{1.0f};
};

struct BimModelGeoreferenceMetadata {
  bool hasSourceUpAxis{false};
  std::string sourceUpAxis{};
  bool hasCoordinateOffset{false};
  glm::dvec3 coordinateOffset{0.0};
  std::string coordinateOffsetSource{};
  std::string crsName{};
  std::string crsAuthority{};
  std::string crsCode{};
  std::string mapConversionName{};
};

[[nodiscard]] inline bool
sameBimProductIdentity(const BimElementMetadataView &selected,
                       const BimElementMetadataView &candidate) {
  if (isFederatedBimSourceId(selected.sourceId) || isFederatedBimSourceId(candidate.sourceId))
    return selected.sourceId == candidate.sourceId;
  constexpr uint32_t invalidObjectIndex = std::numeric_limits<uint32_t>::max();
  if (selected.objectIndex != invalidObjectIndex &&
      selected.objectIndex == candidate.objectIndex) {
    return true;
  }
  if (!selected.guid.empty() && !candidate.guid.empty()) {
    return selected.guid == candidate.guid;
  }
  if (!selected.sourceId.empty() && selected.sourceId == candidate.sourceId) {
    return true;
  }
  return false;
}

struct BimIdentityStringHash {
  using is_transparent = void;

  [[nodiscard]] size_t operator()(std::string_view value) const noexcept {
    return std::hash<std::string_view>{}(value);
  }

  [[nodiscard]] size_t operator()(const std::string &value) const noexcept {
    return (*this)(std::string_view(value));
  }

  [[nodiscard]] size_t operator()(const char *value) const noexcept {
    return (*this)(std::string_view(value != nullptr ? value : ""));
  }
};

struct BimIdentityStringEqual {
  using is_transparent = void;

  [[nodiscard]] bool operator()(std::string_view lhs,
                                std::string_view rhs) const noexcept {
    return lhs == rhs;
  }
};

using BimObjectIndexLookup =
    std::unordered_map<std::string, std::vector<uint32_t>,
                       BimIdentityStringHash, BimIdentityStringEqual>;

struct BimSceneStats {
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
  size_t nativeCurveStrokeOpaqueDrawCount{0};
  size_t nativeCurveStrokeTransparentDrawCount{0};
  size_t meshletClusterCount{0};
  size_t meshletSourceClusterCount{0};
  size_t meshletEstimatedClusterCount{0};
  size_t meshletObjectReferenceCount{0};
  size_t meshletGpuResidentObjectCount{0};
  size_t meshletGpuResidentClusterCount{0};
  VkDeviceSize meshletGpuBufferBytes{0};
  bool meshletGpuComputeReady{false};
  bool meshletGpuDispatchPending{false};
  uint32_t meshletMaxLodLevel{0};
  size_t gpuCompactionInputDrawCount{0};
  size_t gpuCompactionOutputCapacity{0};
  VkDeviceSize gpuCompactionBufferBytes{0};
  bool gpuCompactionReady{false};
  bool gpuCompactionDispatchPending{false};
  bool optimizedModelMetadataCacheable{false};
  bool optimizedModelMetadataCacheHit{false};
  bool optimizedModelMetadataCacheStale{false};
  bool optimizedModelMetadataCacheWriteSucceeded{false};
  size_t floorPlanDrawCount{0};
  size_t uniqueTypeCount{0};
  size_t uniqueStoreyCount{0};
  size_t uniqueMaterialCount{0};
  size_t uniqueDisciplineCount{0};
  size_t uniquePhaseCount{0};
  size_t uniqueFireRatingCount{0};
  size_t uniqueLoadBearingCount{0};
  size_t uniqueStatusCount{0};
};

enum class BimDisciplinePreset : uint32_t {
  None = 0,
  Architecture = 1,
  MepXray = 2,
};

[[nodiscard]] inline bool bimComponentVisible(
    const std::shared_ptr<const std::vector<uint8_t>> &visibility,
    uint32_t objectIndex) noexcept {
  return !visibility || objectIndex >= visibility->size() || (*visibility)[objectIndex] != 0u;
}

struct BimDrawFilter {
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
  uint32_t selectedObjectIndex{std::numeric_limits<uint32_t>::max()};
  BimDisciplinePreset disciplinePreset{BimDisciplinePreset::None};
  bool phaseTimelineEnabled{false};
  uint32_t phaseTimelineActiveIndex{0};
  bool phaseTimelineShowExisting{true};
  bool phaseTimelineShowNew{true};
  bool phaseTimelineShowDemolished{false};
  bool phaseTimelineGhostFuture{false};
  // Immutable occurrence-indexed visibility. A zero byte hides that occurrence
  // in addition to the regular editor filters.
  std::shared_ptr<const std::vector<uint8_t>> componentVisibility;
  std::string storeyId{};

  bool operator==(const BimDrawFilter &) const = default;

  [[nodiscard]] bool active() const {
    return (typeFilterEnabled && !type.empty()) ||
           (storeyFilterEnabled && (!storey.empty() || !storeyId.empty())) ||
           (materialFilterEnabled && !material.empty()) ||
           (disciplineFilterEnabled && !discipline.empty()) ||
           (phaseFilterEnabled && !phase.empty()) ||
           (fireRatingFilterEnabled && !fireRating.empty()) ||
           (loadBearingFilterEnabled && !loadBearing.empty()) ||
           (statusFilterEnabled && !status.empty()) ||
           (drawBudgetEnabled && drawBudgetMaxObjects > 0u) ||
           ((isolateSelection || hideSelection) &&
            selectedObjectIndex != std::numeric_limits<uint32_t>::max()) ||
           disciplinePreset != BimDisciplinePreset::None ||
           phaseTimelineEnabled || componentVisibility != nullptr;
  }

  [[nodiscard]] bool requiresCpuFiltering() const {
    return disciplinePreset != BimDisciplinePreset::None ||
           phaseTimelineEnabled || componentVisibility != nullptr;
  }
};

struct BimMeshletClusterMetadata {
  uint32_t meshId{0};
  uint32_t firstIndex{0};
  uint32_t indexCount{0};
  uint32_t triangleCount{0};
  uint32_t lodLevel{0};
  glm::vec3 boundsCenter{0.0f};
  float boundsRadius{0.0f};
  bool estimated{false};
};

struct BimObjectLodStreamingMetadata {
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
  uint32_t sourceElementIndex{std::numeric_limits<uint32_t>::max()};
  uint32_t meshId{0};
  BimGeometryKind geometryKind{BimGeometryKind::Mesh};
  uint32_t firstCluster{0};
  uint32_t clusterCount{0};
  uint32_t maxLodLevel{0};
  uint32_t triangleCount{0};
  bool estimatedClusters{false};
};

struct BimMeshletGpuCluster {
  glm::uvec4 drawRange{0};
  glm::uvec4 lodInfo{0};
  glm::vec4 boundsCenterRadius{0.0f};
};

struct BimMeshletGpuObjectLod {
  glm::uvec4 objectInfo{0};
  glm::uvec4 clusterInfo{0};
};

struct BimMeshletResidencyEntry {
  uint32_t flags{0};
  uint32_t selectedLod{0};
  uint32_t firstCluster{0};
  uint32_t clusterCount{0};
};

struct BimMeshletResidencyPushConstants {
  uint32_t objectCount{0};
  uint32_t forceResident{0};
  uint32_t drawBudgetMaxObjects{0};
  uint32_t selectedObjectIndex{std::numeric_limits<uint32_t>::max()};
  int32_t lodBias{0};
  float screenErrorPixels{2.0f};
  float viewportHeightPixels{1.0f};
  uint32_t flags{0};
};

struct BimMeshletResidencySettings {
  bool autoLod{true};
  bool drawBudgetEnabled{false};
  bool pauseStreaming{false};
  bool keepSelectedResident{true};
  bool forceResident{false};
  uint32_t drawBudgetMaxObjects{0};
  uint32_t selectedObjectIndex{std::numeric_limits<uint32_t>::max()};
  int32_t lodBias{0};
  float screenErrorPixels{2.0f};
  float viewportHeightPixels{1.0f};
};

struct BimMeshletResidencyStats {
  bool gpuResident{false};
  bool computeReady{false};
  bool dispatchPending{false};
  size_t objectCount{0};
  size_t clusterCount{0};
  size_t residentObjectCount{0};
  size_t residentClusterCount{0};
  VkDeviceSize clusterBufferBytes{0};
  VkDeviceSize objectLodBufferBytes{0};
  VkDeviceSize residencyBufferBytes{0};
};

struct BimVisibilityGpuObjectMetadata {
  glm::uvec4 semanticIds{0};
  glm::uvec4 propertyIds{0};
  glm::uvec4 identity{0};
};

struct BimVisibilityFilterPushConstants {
  uint32_t objectCount{0};
  uint32_t flags{0};
  uint32_t drawBudgetMaxObjects{0};
  uint32_t selectedObjectIndex{std::numeric_limits<uint32_t>::max()};
  uint32_t typeId{0};
  uint32_t storeyId{0};
  uint32_t materialId{0};
  uint32_t disciplineId{0};
  uint32_t phaseId{0};
  uint32_t fireRatingId{0};
  uint32_t loadBearingId{0};
  uint32_t statusId{0};
  uint32_t selectedProductId{0};
  uint32_t pad0{0};
  uint32_t pad1{0};
  uint32_t pad2{0};
};

struct BimVisibilityFilterStats {
  bool gpuResident{false};
  bool computeReady{false};
  bool dispatchPending{false};
  size_t objectCount{0};
  VkDeviceSize metadataBufferBytes{0};
  VkDeviceSize visibilityMaskBufferBytes{0};
};

struct BimDrawCompactionPushConstants {
  uint32_t inputDrawCount{0};
  uint32_t outputCapacity{0};
  uint32_t objectCount{0};
  uint32_t flags{0};
};

struct BimDrawCompactionStats {
  bool gpuResident{false};
  bool computeReady{false};
  bool dispatchPending{false};
  bool drawsValid{false};
  size_t inputDrawCount{0};
  size_t outputCapacity{0};
  VkDeviceSize inputBufferBytes{0};
  VkDeviceSize outputBufferBytes{0};
  VkDeviceSize countBufferBytes{0};
};

enum class BimDrawCompactionSlot : uint32_t {
  OpaqueSingleSided = 0,
  OpaqueWindingFlipped = 1,
  OpaqueDoubleSided = 2,
  TransparentSingleSided = 3,
  TransparentWindingFlipped = 4,
  TransparentDoubleSided = 5,
  NativePointOpaque = 6,
  NativePointTransparent = 7,
  NativeCurveOpaque = 8,
  NativeCurveTransparent = 9,
  NativeCurveStrokeOpaque = 10,
  NativeCurveStrokeTransparent = 11,
  ViewportOpaqueSingleSided = 12,
  ViewportOpaqueWindingFlipped = 13,
  ViewportOpaqueDoubleSided = 14,
  Count = 15,
};

[[nodiscard]] inline constexpr bool isBimViewportCompactionSlot(BimDrawCompactionSlot slot) {
  return slot >= BimDrawCompactionSlot::ViewportOpaqueSingleSided &&
         slot < BimDrawCompactionSlot::Count;
}

inline constexpr size_t kBimDrawCompactionSlotCount =
    static_cast<size_t>(BimDrawCompactionSlot::Count);

struct BimDrawCompactionSlotResources {
  std::vector<container::gpu::GpuDrawIndexedIndirectCommand> uploadScratch{};
  container::gpu::AllocatedBuffer inputBuffer{};
  container::gpu::AllocatedBuffer indirectBuffer{};
  container::gpu::AllocatedBuffer countBuffer{};
  BimDrawCompactionStats stats{};
  const DrawCommand *inputSourceData{nullptr};
  size_t inputSourceSize{0};
  uint64_t inputSourceRevision{0};
  bool descriptorsDirty{false};
  bool dispatchPending{false};
};

static_assert(
    sizeof(BimMeshletGpuCluster) == 48,
    "BimMeshletGpuCluster must match shaders/bim_meshlet_residency.slang.");
static_assert(
    sizeof(BimMeshletGpuObjectLod) == 32,
    "BimMeshletGpuObjectLod must match shaders/bim_meshlet_residency.slang.");
static_assert(
    sizeof(BimMeshletResidencyEntry) == 16,
    "BimMeshletResidencyEntry must match shaders/bim_meshlet_residency.slang.");
static_assert(sizeof(BimMeshletResidencyPushConstants) == 32,
              "BimMeshletResidencyPushConstants must match "
              "shaders/bim_meshlet_residency.slang.");
static_assert(sizeof(BimVisibilityGpuObjectMetadata) == 48,
              "BimVisibilityGpuObjectMetadata must match "
              "shaders/bim_visibility_filter.slang.");
static_assert(sizeof(BimVisibilityFilterPushConstants) == 64,
              "BimVisibilityFilterPushConstants must match "
              "shaders/bim_visibility_filter.slang.");
static_assert(sizeof(BimDrawCompactionPushConstants) == 16,
              "BimDrawCompactionPushConstants must match "
              "shaders/bim_draw_compact.slang.");

struct BimOptimizedModelMetadata {
  bool cacheable{false};
  bool hasSourceMeshletClusters{false};
  bool cacheHit{false};
  bool cacheStale{false};
  bool cacheWriteAttempted{false};
  bool cacheWriteSucceeded{false};
  std::string cacheKey{};
  std::string cachePath{};
  std::string cacheStatus{};
  size_t meshObjectCount{0};
  size_t meshletClusterCount{0};
  size_t sourceMeshletClusterCount{0};
  size_t estimatedMeshletClusterCount{0};
  size_t objectClusterReferenceCount{0};
  uint32_t maxLodLevel{0};
};

struct BimDrawBudgetLodStats {
  bool enabled{false};
  uint32_t maxObjects{0};
  size_t visibleObjectCount{0};
  size_t visibleMeshObjectCount{0};
  size_t visibleMeshletClusterReferences{0};
  uint32_t visibleMaxLodLevel{0};
};

struct BimGeometryDrawLists {
  std::vector<DrawCommand> opaqueDrawCommands{};
  std::vector<DrawCommand> opaqueSingleSidedDrawCommands{};
  std::vector<DrawCommand> opaqueWindingFlippedDrawCommands{};
  std::vector<DrawCommand> opaqueDoubleSidedDrawCommands{};
  std::vector<DrawCommand> transparentDrawCommands{};
  std::vector<DrawCommand> transparentSingleSidedDrawCommands{};
  std::vector<DrawCommand> transparentWindingFlippedDrawCommands{};
  std::vector<DrawCommand> transparentDoubleSidedDrawCommands{};

  void clear() {
    opaqueDrawCommands.clear();
    opaqueSingleSidedDrawCommands.clear();
    opaqueWindingFlippedDrawCommands.clear();
    opaqueDoubleSidedDrawCommands.clear();
    transparentDrawCommands.clear();
    transparentSingleSidedDrawCommands.clear();
    transparentWindingFlippedDrawCommands.clear();
    transparentDoubleSidedDrawCommands.clear();
  }

  void reserve(size_t opaqueCount, size_t transparentCount) {
    opaqueDrawCommands.reserve(opaqueCount);
    opaqueSingleSidedDrawCommands.reserve(opaqueCount);
    opaqueWindingFlippedDrawCommands.reserve(opaqueCount);
    opaqueDoubleSidedDrawCommands.reserve(opaqueCount);
    transparentDrawCommands.reserve(transparentCount);
    transparentSingleSidedDrawCommands.reserve(transparentCount);
    transparentWindingFlippedDrawCommands.reserve(transparentCount);
    transparentDoubleSidedDrawCommands.reserve(transparentCount);
  }
};

struct BimDrawLists {
  std::vector<DrawCommand> opaqueDrawCommands{};
  std::vector<DrawCommand> opaqueSingleSidedDrawCommands{};
  std::vector<DrawCommand> opaqueWindingFlippedDrawCommands{};
  std::vector<DrawCommand> opaqueDoubleSidedDrawCommands{};
  std::vector<DrawCommand> transparentDrawCommands{};
  std::vector<DrawCommand> transparentSingleSidedDrawCommands{};
  std::vector<DrawCommand> transparentWindingFlippedDrawCommands{};
  std::vector<DrawCommand> transparentDoubleSidedDrawCommands{};
  BimGeometryDrawLists points{};
  BimGeometryDrawLists curves{};
  BimGeometryDrawLists nativePoints{};
  BimGeometryDrawLists nativeCurves{};
  BimGeometryDrawLists nativeCurveStrokes{};

  void clear() {
    opaqueDrawCommands.clear();
    opaqueSingleSidedDrawCommands.clear();
    opaqueWindingFlippedDrawCommands.clear();
    opaqueDoubleSidedDrawCommands.clear();
    transparentDrawCommands.clear();
    transparentSingleSidedDrawCommands.clear();
    transparentWindingFlippedDrawCommands.clear();
    transparentDoubleSidedDrawCommands.clear();
    points.clear();
    curves.clear();
    nativePoints.clear();
    nativeCurves.clear();
    nativeCurveStrokes.clear();
  }
};

// Owns sidecar model draw data independently from the regular scene graph.
// Supports dotbim, tessellated IFC, IFCX, USD/USDC/USDZ meshes, and
// glTF fallback content routed through the same BIM render passes.
class BimManager {
  struct PreparedDrawData;

public:
  BimManager(std::shared_ptr<container::gpu::VulkanDevice> device,
             container::gpu::AllocationManager &allocationManager,
             container::gpu::PipelineManager &pipelineManager);
  ~BimManager();

  BimManager(const BimManager &) = delete;
  BimManager &operator=(const BimManager &) = delete;

  // Configure before loading a model. The label map follows the installed BIM
  // scene lifetime. Appearance optionally tints only its runtime materials.
  void enableSensorLabels(std::string sourceNamespace,
                          std::optional<double> metersPerRendererUnit = std::nullopt,
                          std::optional<robotics::SensorAppearanceSettings> appearance = std::nullopt);
  [[nodiscard]] const robotics::BimSensorLabelMap* sensorLabels() const noexcept {
    return sensorLabels_.get();
  }
  void loadModel(const std::string &path, float importScale,
                 container::scene::SceneManager &sceneManager,
                 std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions = {},
                 bool generateGeometryLods = false,
                 const std::filesystem::path &derivedCacheDirectory = {});
  struct PreparedScene {
    PreparedScene();
    ~PreparedScene();
    PreparedScene(PreparedScene &&) noexcept;
    PreparedScene &operator=(PreparedScene &&) noexcept;

    [[nodiscard]] BimMetadataTableView metadata() const noexcept;
    [[nodiscard]] const BimRelationshipGraph &relationships() const;
    // The upload batch must finish or release these views before the arrays move.
    [[nodiscard]] std::array<gpu::GeometryUploadSource, 2> geometryUploadSources() const;
    [[nodiscard]] bool discardGeometryLods();

    container::geometry::dotbim::Model model;
    std::filesystem::path assetPath;
    std::string format;
    std::string requestedPath;
    std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions;
    std::vector<container::geometry::Vertex> uploadVertices;
    std::vector<uint32_t> uploadIndices;
    std::vector<util::ContentFingerprint> sourceLayerFingerprints;
    size_t sourceIndexCount{};
    std::unordered_map<uint32_t, std::vector<geometry::GeometryLodRange>> geometryLodRanges;
    BimFloorPlanOverlayData floorPlanGround;
    BimFloorPlanOverlayData floorPlanSourceElevation;
    std::vector<BimMeshletClusterMetadata> meshletClusters;
    BimOptimizedModelMetadata optimizedMetadata;
    BimDerivedCacheReport derivedCache;
    std::unique_ptr<PreparedDrawData> drawData;
  };
  // CPU-only staging. The optional observer runs inline and may request a stop.
  // It must not access live renderer state or Vulkan resources.
  // The profiling observer receives one notification at the start of each stage.
  // Native BIM paths retain fingerprints from the exact imported source bytes.
  [[nodiscard]] static PreparedScene prepareScene(const std::string &path,
                                                  float importScale,
      std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions = {},
      std::stop_token stop = {},
      const std::function<void(std::string_view)> &progress = {},
      const std::function<void(std::string_view)> &profileStage = {},
      bool generateGeometryLods = false,
      const std::filesystem::path &derivedCacheDirectory = {});
  // Load only the semantic labels for a separately verified, installed model.
  [[nodiscard]] static robotics::BimSensorLabelMap prepareEquipmentIdentity(const std::string& path, float importScale,
      const std::string& sourceNamespace, std::span<const util::ContentFingerprint> installedLayers);
  [[nodiscard]] static PreparedScene prepareIfcFederation(
      geometry::dotbim::Model model, const std::filesystem::path &identity,
      std::vector<util::ContentFingerprint> fingerprints, bool generateGeometryLods,
      std::stop_token stop = {},
      const std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>> &authoredLods = {});
  [[nodiscard]] const auto& openVdbOptions() const { return openVdbOptions_; }
  [[nodiscard]] const BimDerivedCacheReport &derivedCacheReport() const noexcept { return derivedCacheReport_; }
  // Optional raster ranges may be dropped when the source geometry fits alone.
  void checkPreparedSceneBudget(PreparedScene&, bool replacingSceneTextures,
                                VkDeviceSize releasingPrimaryLodBytes = 0,
                                const gpu::GeometryUploadResult* stagedGeometry = nullptr,
                                VkDeviceSize releasingTextureTailBytes = 0) const;
  void loadPreparedScene(PreparedScene &&prepared,
                         container::scene::SceneManager &sceneManager,
                         gpu::GeometryUploadResult* stagedGeometry = nullptr);
  // Commit/unload checkpoints run on the calling render thread. The callback
  // may present a standalone progress frame, but must not reenter scene APIs.
  void setLoadProgressCallback(std::function<void(std::string_view)> callback);
  void clear();
  void createMeshletResidencyResources(const std::filesystem::path &shaderDir);
  void beginVisibilityFrame(uint32_t imageIndex);
  [[nodiscard]] bool beginViewportCulling(bool requested);
  void discardViewportCulling(uint32_t imageIndex) noexcept;
  [[nodiscard]] bool viewportFrustumReady(uint32_t imageIndex) const;
  [[nodiscard]] bool viewportOcclusionReady(uint32_t imageIndex) const;
  void recordViewportOcclusionCull(VkCommandBuffer cmd, uint32_t imageIndex,
                                    VkImageView depthPyramid);
  void
  updateMeshletResidencySettings(const BimMeshletResidencySettings &settings);
  void updateVisibilityFilterSettings(const BimDrawFilter &filter, uint32_t imageIndex);
  // Returned pointers belong to the acquired image until it is reused.
  [[nodiscard]] BimFrameMeshDrawLists renderGeometryLods(
      const BimFrameMeshDrawLists &source, uint32_t imageIndex,
      const geometry::GeometryLodView &view, float pixelLimit,
      uint32_t selectedObjectIndex);
  [[nodiscard]] std::optional<BimGeometryLodDrawInfo>
  geometryLodDrawInfo(uint32_t objectIndex) const;
  // Counts mesh instances after the semantic filter, before raster visibility.
  [[nodiscard]] BimGeometryLodStats geometryLodStats(const BimDrawFilter &filter);
  void prepareDrawCompaction(BimDrawCompactionSlot slot,
                             const std::vector<DrawCommand> &commands,
                             bool dynamicSource = false);
  [[nodiscard]] bool hasCoarseGeometryLodSelections(uint32_t imageIndex) const noexcept;
  void prepareDrawCompaction(const std::vector<DrawCommand> &commands);
  void recordMeshletResidencyUpdate(VkCommandBuffer cmd, VkBuffer cameraBuffer,
                                    VkDeviceSize cameraBufferSize,
                                    VkBuffer objectBuffer,
                                    VkDeviceSize objectBufferSize);
  void recordVisibilityFilterUpdate(VkCommandBuffer cmd);
  void recordDrawCompactionUpdate(VkCommandBuffer cmd);
  void drawCompacted(BimDrawCompactionSlot slot, VkCommandBuffer cmd) const;
  void drawCompacted(BimDrawCompactionSlot slot, VkCommandBuffer cmd, uint32_t imageIndex) const;
  void drawCompactedOpaqueSingleSided(VkCommandBuffer cmd) const;

  [[nodiscard]] bool hasScene() const;
  [[nodiscard]] const std::string &modelPath() const { return modelPath_; }
  [[nodiscard]] const std::filesystem::path &loadedSourcePath() const { return loadedSourcePath_; }
  [[nodiscard]] std::span<const util::ContentFingerprint> modelSourceFingerprints() const noexcept {
    return modelSourceFingerprints_;
  }
  [[nodiscard]] std::optional<double> modelMetersPerRendererUnit() const noexcept {
    return modelMetersPerRendererUnit_;
  }
  [[nodiscard]] const container::geometry::ImportReport &importReport() const {
    return importReport_;
  }

  [[nodiscard]] container::gpu::BufferSlice vertexSlice() const {
    return vertexSlice_;
  }
  [[nodiscard]] container::gpu::BufferSlice indexSlice() const {
    return indexSlice_;
  }
  [[nodiscard]] VkIndexType indexType() const { return VK_INDEX_TYPE_UINT32; }
  [[nodiscard]] std::span<const container::geometry::Vertex> vertices() const {
    return vertices_;
  }
  [[nodiscard]] std::span<const uint32_t> indices() const { return indices_; }
  [[nodiscard]] uint64_t geometryRevision() const { return geometryRevision_; }
  [[nodiscard]] container::scene::SceneAssetId geometryAssetId() const noexcept {
    return geometryAssetId_;
  }
  // Advances on clear and after complete metadata installation, including
  // replacements that reuse metadata storage or geometry revision values.
  [[nodiscard]] uint64_t metadataRevision() const {
    return statisticsRevision_;
  }

  [[nodiscard]] const std::vector<container::gpu::ObjectData> &
  objectData() const {
    return objectData_;
  }
  [[nodiscard]] BimMetadataTableView elementMetadata() const {
    return elementMetadata_.view();
  }
  [[nodiscard]] std::span<const container::geometry::dotbim::SpaceWithoutDrawableGeometry>
  spacesWithoutDrawableGeometry() const { return spacesWithoutDrawableGeometry_; }
  [[nodiscard]] BimCoordinationOverlayResult buildCoordinationOverlay(
      const BimCoordinationOverlayBuildOptions &options,
      std::span<const BimCoordinationOverlayClashPair> clashPairs = {},
      std::span<const BimCoordinationOverlayIssuePin> issuePins = {}) const;
  // A live overlay may be referenced by older graphics submissions. The
  // callback retires those readers before replacing a published buffer.
  // An empty callback is valid when the caller already retired all readers.
  using RetireOverlayReaders = std::function<void()>;
  bool rebuildCoordinationMarkerGeometry(
      const BimCoordinationOverlayResult &overlay,
      const RetireOverlayReaders& retireReaders, float markerRadius = 0.35f);
  void clearCoordinationMarkerGeometry(const RetireOverlayReaders& retireReaders);
  [[nodiscard]] const BimCoordinationMarkerDrawData &
  coordinationMarkerDrawData() const {
    return coordinationMarkerDrawData_;
  }
  bool rebuildSectionPlaneVisualGeometry(glm::vec4 plane, float size,
                                         glm::vec3 color, const RetireOverlayReaders& retireReaders);
  void clearSectionPlaneVisualGeometry(const RetireOverlayReaders& retireReaders);
  [[nodiscard]] const BimSectionPlaneVisualDrawData &
  sectionPlaneVisualDrawData() const {
    return sectionPlaneVisualDrawData_;
  }
  [[nodiscard]] const BimSpatialHierarchy &spatialHierarchy() const {
    return spatialHierarchy_;
  }
  [[nodiscard]] const BimRelationshipGraph &relationshipGraph() const {
    return relationshipGraph_;
  }
  [[nodiscard]] std::optional<BimElementMetadataView>
  metadataForObject(uint32_t objectIndex) const;
  [[nodiscard]] std::span<const uint32_t>
  objectIndicesForGuid(std::string_view guid) const;
  [[nodiscard]] std::span<const uint32_t>
  objectIndicesForSourceId(std::string_view sourceId) const;
  [[nodiscard]] BimElementBounds
  elementBoundsForObject(uint32_t objectIndex) const;
  [[nodiscard]] const std::vector<std::string> &elementTypes() const;
  [[nodiscard]] const std::vector<std::string> &elementStoreys() const;
  [[nodiscard]] const std::vector<std::string> &elementMaterials() const;
  [[nodiscard]] const std::vector<std::string> &elementDisciplines() const;
  [[nodiscard]] const std::vector<std::string> &elementPhases() const;
  [[nodiscard]] const std::vector<std::string> &elementFireRatings() const;
  [[nodiscard]] const std::vector<std::string> &
  elementLoadBearingValues() const;
  [[nodiscard]] const std::vector<std::string> &elementStatuses() const;
  [[nodiscard]] const std::vector<BimStoreyRange> &elementStoreyRanges() const;
  [[nodiscard]] const BimModelUnitMetadata &modelUnitMetadata() const;
  [[nodiscard]] const BimModelGeoreferenceMetadata &
  modelGeoreferenceMetadata() const;
  [[nodiscard]] BimSemanticColorMode semanticColorMode() const {
    return semanticColorMode_;
  }
  bool setSemanticColorMode(BimSemanticColorMode mode);
  // Publish complete current-world transforms without changing imported text,
  // geometry, product identity or temporal source tokens. Caller retires GPU
  // readers through the frame's existing synchronization before publication.
  bool setObjectTransforms(
      std::span<const container::gpu::ObjectTransformUpdate> updates);
  // Check the same CPU publication and buffer readiness policy without writes.
  void validateObjectTransforms(
      std::span<const container::gpu::ObjectTransformUpdate> updates) const;
  void setRootTranslation(glm::vec3 translation);
  [[nodiscard]] glm::vec3 rootTranslation() const { return temporalRootTranslation_; }
  [[nodiscard]] BimSceneStats sceneStats() const;
  [[nodiscard]] const container::scene::ImmutableSceneTriangleBatches &
  sceneProviderTriangleBatches() const;
  [[nodiscard]] container::scene::SceneProviderBounds
  sceneProviderBounds() const;
  [[nodiscard]] const BimOptimizedModelMetadata &
  optimizedModelMetadata() const {
    return optimizedModelMetadata_;
  }
  [[nodiscard]] std::span<const BimMeshletClusterMetadata>
  meshletClusters() const {
    return meshletClusters_;
  }
  [[nodiscard]] std::span<const BimObjectLodStreamingMetadata>
  objectLodStreamingMetadata() const {
    return objectLodMetadata_;
  }
  [[nodiscard]] const BimMeshletResidencyStats &meshletResidencyStats() const {
    return meshletResidencyStats_;
  }
  [[nodiscard]] const container::gpu::AllocatedBuffer &
  meshletClusterBuffer() const {
    return meshletClusterBuffer_;
  }
  [[nodiscard]] const container::gpu::AllocatedBuffer &
  meshletObjectLodBuffer() const {
    return meshletObjectLodBuffer_;
  }
  [[nodiscard]] const container::gpu::AllocatedBuffer &
  meshletResidencyBuffer() const {
    return meshletResidencyBuffer_;
  }
  [[nodiscard]] const container::gpu::AllocatedBuffer &
  visibilityMaskBuffer() const {
    return visibilityFrame().mask;
  }
  [[nodiscard]] const BimVisibilityFilterStats &visibilityFilterStats() const {
    return visibilityFilterStats_;
  }
  [[nodiscard]] bool visibilityMaskReadyForDrawCompaction() const;
  [[nodiscard]] const BimDrawCompactionStats &drawCompactionStats() const {
    return visibilityFrame().draws[static_cast<size_t>(
                                    BimDrawCompactionSlot::OpaqueSingleSided)]
        .stats;
  }
  [[nodiscard]] const BimDrawCompactionStats &
  drawCompactionStats(BimDrawCompactionSlot slot) const;
  [[nodiscard]] bool drawCompactionReady() const {
    return drawCompactionReady(BimDrawCompactionSlot::OpaqueSingleSided);
  }
  [[nodiscard]] bool drawCompactionReady(BimDrawCompactionSlot slot) const;
  [[nodiscard]] bool drawCompactionReady(BimDrawCompactionSlot slot, uint32_t imageIndex) const;
  [[nodiscard]] BimDrawBudgetLodStats
  drawBudgetLodStats(const BimDrawFilter &filter) const;
  [[nodiscard]] bool objectMatchesFilter(uint32_t objectIndex,
                                         const BimDrawFilter &filter) const;
  [[nodiscard]] const BimDrawLists &
  filteredDrawLists(const BimDrawFilter &filter);
  [[nodiscard]] uint64_t objectDataRevision() const {
    return objectDataRevision_;
  }
  [[nodiscard]] uint64_t transformRevision() const { return transformRevision_; }
  // Resize after retiring every reader. An upload only changes the retired
  // swapchain image selected by the caller.
  void resizeObjectFrames(uint32_t imageCount);
  void uploadObjectFrame(uint32_t imageIndex,
      std::span<const container::gpu::ObjectData> temporalObjects = {});
  [[nodiscard]] VkBuffer objectBuffer(uint32_t imageIndex) const {
    return imageIndex < objectBuffers_.size() ? objectBuffers_[imageIndex].buffer : VK_NULL_HANDLE;
  }
  [[nodiscard]] VkDeviceSize objectBufferSize() const;
  [[nodiscard]] std::span<const container::gpu::AllocatedBuffer> objectBuffers() const {
    return objectBuffers_;
  }

  [[nodiscard]] const std::vector<DrawCommand> &opaqueDrawCommands() const {
    return opaqueDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  opaqueSingleSidedDrawCommands() const {
    return opaqueSingleSidedDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  opaqueWindingFlippedDrawCommands() const {
    return opaqueWindingFlippedDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  opaqueDoubleSidedDrawCommands() const {
    return opaqueDoubleSidedDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  transparentDrawCommands() const {
    return transparentDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  transparentSingleSidedDrawCommands() const {
    return transparentSingleSidedDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  transparentWindingFlippedDrawCommands() const {
    return transparentWindingFlippedDrawCommands_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  transparentDoubleSidedDrawCommands() const {
    return transparentDoubleSidedDrawCommands_;
  }
  [[nodiscard]] const BimGeometryDrawLists &pointDrawLists() const {
    return pointDrawLists_;
  }
  [[nodiscard]] const BimGeometryDrawLists &curveDrawLists() const {
    return curveDrawLists_;
  }
  [[nodiscard]] const BimGeometryDrawLists &nativePointDrawLists() const {
    return nativePointDrawLists_;
  }
  [[nodiscard]] const BimGeometryDrawLists &nativeCurveDrawLists() const {
    return nativeCurveDrawLists_;
  }
  [[nodiscard]] const BimGeometryDrawLists &nativeCurveStrokeDrawLists() const {
    return nativeCurveStrokeDrawLists_;
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  floorPlanGroundDrawCommands(std::string_view storey = {},
                              std::string_view storeyId = {}) const {
    return floorPlanGround_.commands(storey, storeyId);
  }
  [[nodiscard]] const std::vector<DrawCommand> &
  floorPlanSourceElevationDrawCommands(std::string_view storey = {},
                                       std::string_view storeyId = {}) const {
    return floorPlanSourceElevation_.commands(storey, storeyId);
  }
  [[nodiscard]] const std::vector<DrawCommand> &floorPlanDrawCommands() const {
    return floorPlanGroundDrawCommands();
  }
  [[nodiscard]] BimFloorPlanDrawView floorPlanDraws(bool sourceElevation,
                                                  const BimDrawFilter &filter) const;
  [[nodiscard]] std::vector<BimDrawingExportLine>
  floorPlanDrawingExportLines(bool sourceElevation, glm::vec3 color,
                               float lineWidthMm, std::string_view storey = {},
                               std::string_view storeyId = {}) const;
  [[nodiscard]] std::vector<BimDrawingExportLine>
  floorPlanDrawingExportLines(bool sourceElevation, glm::vec3 color,
                             float lineWidthMm, const BimDrawFilter &filter,
                             std::optional<glm::vec4> sectionPlane = {},
                             const gpu::SceneClipState &boxClip = {}) const;
  [[nodiscard]] std::vector<BimDrawingExportLine> elevationDrawingExportLines(
      glm::vec3 towardViewer, const BimDrawFilter &filter, bool curvesVisible,
      std::optional<glm::vec4> sectionPlane = {},
      const gpu::SceneClipState &boxClip = {}) const;
  [[nodiscard]] std::vector<BimDrawingExportLine> sectionDrawingExportLines(
      glm::vec4 sectionPlane, const BimDrawFilter &filter,
      const gpu::SceneClipState &boxClip = {}) const;
  [[nodiscard]] BimSiteSectionDrawing siteSectionDrawingLines(
      glm::dvec2 startXZ, glm::dvec2 endXZ, const BimDrawFilter &filter) const;
  [[nodiscard]] bool hasFloorPlanOverlay() const {
    return floorPlanGround_.valid() || floorPlanSourceElevation_.valid();
  }
  [[nodiscard]] FrameBimServiceRouteDraws serviceRouteDraws(
      const BimServiceRouteOverlaySettings &settings,
      const BimDrawFilter &filter) const;
  [[nodiscard]] const BimServiceRouteStatistics &serviceRouteStatistics() const {
    return serviceRouteStatistics_;
  }
  [[nodiscard]] std::optional<BimServiceRouteObjectInfo>
  serviceRouteObjectInfo(uint32_t objectIndex) const;
  [[nodiscard]] BimPickHit pickServiceRoute(
      const gpu::CameraData &cameraData, VkExtent2D viewportExtent,
      double cursorX, double cursorY, const BimServiceRouteOverlaySettings &settings,
      const BimDrawFilter &filter, bool sectionPlaneEnabled,
      glm::vec4 sectionPlane, const gpu::SceneClipState &boxClip) const;
  bool rebuildSectionClipCapGeometry(
      const BimSectionCapBuildOptions &options, const RetireOverlayReaders &retireReaders,
      const BimDrawFilter &filter);
  void clearSectionClipCapGeometry(const RetireOverlayReaders& retireReaders);
  [[nodiscard]] const BimSectionClipCapDrawData &
  sectionClipCapDrawData() const {
    return sectionClipCapDrawData_;
  }
  [[nodiscard]] BimPickHit
  pickRenderableObject(const container::gpu::CameraData &cameraData,
                       VkExtent2D viewportExtent, double cursorX,
                       double cursorY, bool sectionPlaneEnabled = false,
                       glm::vec4 sectionPlane = {0.0f, 1.0f, 0.0f, 0.0f},
                       bool skipNativeCurveStrokes = false,
                       const container::gpu::SceneClipState &boxClip = {},
                       const BimDrawFilter *filter = nullptr) const;
  [[nodiscard]] BimPickHit
  pickNativeCurveStroke(const container::gpu::CameraData &cameraData,
                        VkExtent2D viewportExtent, double cursorX,
                        double cursorY, const BimDrawFilter &filter,
                        bool sectionPlaneEnabled, glm::vec4 sectionPlane,
                        const container::gpu::SceneClipState &boxClip = {}) const;
  [[nodiscard]] BimPickHit pickTransparentRenderableObject(
      const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
      double cursorX, double cursorY, bool sectionPlaneEnabled = false,
      glm::vec4 sectionPlane = {0.0f, 1.0f, 0.0f, 0.0f},
      const container::gpu::SceneClipState &boxClip = {}) const;
  [[nodiscard]] BimPickHit pickMeasurementSurface(
      const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
      double cursorX, double cursorY, bool sectionPlaneEnabled,
      glm::vec4 sectionPlane, const container::gpu::SceneClipState &boxClip,
      const BimDrawFilter &filter, std::optional<uint32_t> visibleObjectIndex,
      MeasurementSurfaceHit &surface) const;
  [[nodiscard]] uint32_t measurementSurfaceOccurrenceForObject(uint32_t objectIndex) const;
  [[nodiscard]] std::optional<uint32_t> measurementSourceTriangleOrdinal(
      uint32_t objectIndex, uint32_t sourceFirstIndex) const;
  [[nodiscard]] std::optional<MeasurementSourceFace> measurementSourceFace(
      uint32_t objectIndex, uint32_t triangleOrdinal) const;
  [[nodiscard]] std::vector<MeasurementSurfaceTriangle>
  measurementSurfaceTriangles(uint32_t occurrence) const;
  [[nodiscard]] std::vector<MeasurementRegionFace>
  measurementRegionFaces(const BimDrawFilter &filter) const;
  void
  collectDrawCommandsForObject(uint32_t objectIndex,
                               std::vector<DrawCommand> &outCommands) const;
  void collectNativePointDrawCommandsForObject(
      uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const;
  void collectNativeCurveDrawCommandsForObject(
      uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const;
  void collectNativeCurveStrokeDrawCommandsForObject(
      uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const;

private:
  friend struct BimVisibilityGpuTestAccess;
  [[nodiscard]] std::vector<BimDrawingExportLine> physicalDrawingExportLines(
      BimDrawingExportMode mode, glm::dvec3 towardViewer,
      const BimDrawFilter &filter, bool curvesVisible,
      std::optional<glm::dvec4> sectionPlane,
      const gpu::SceneClipState &boxClip) const;
  [[nodiscard]] std::vector<uint32_t> changedTransformObjects(
      std::span<const container::gpu::ObjectTransformUpdate> updates) const;
  struct MeshRange {
    uint32_t meshId{0};
    uint32_t firstIndex{0};
    uint32_t indexCount{0};
    glm::vec3 boundsCenter{0.0f};
    float boundsRadius{0.0f};
  };

  [[nodiscard]] static std::filesystem::path
  resolveModelPath(const std::string &path);
  [[nodiscard]] static PreparedScene readSceneSource(const std::string& path, const std::filesystem::path& resolved,
      float importScale, std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions,
      std::stop_token stop);
  void notifyLoadProgress(std::string_view stage) const;

  void loadDotBim(const std::filesystem::path &path, float importScale,
                  container::scene::SceneManager &sceneManager);
  void loadIfc(const std::filesystem::path &path, float importScale,
               container::scene::SceneManager &sceneManager);
  void loadIfcx(const std::filesystem::path &path, float importScale,
                container::scene::SceneManager &sceneManager);
  void loadIfcWithPreparedSidecarFallback(
      const std::filesystem::path &path, float importScale,
      container::scene::SceneManager &sceneManager);
  void loadGltfFallback(const std::filesystem::path &path, float importScale,
                        container::scene::SceneManager &sceneManager);
  void loadPreparedModel(const container::geometry::dotbim::Model &model,
                         const std::filesystem::path &path,
                         std::string_view format,
                         container::scene::SceneManager &sceneManager,
                         PreparedScene *prepared = nullptr,
                         gpu::GeometryUploadResult* stagedGeometry = nullptr);
  void adoptPreparedGeometry(PreparedScene&, gpu::GeometryUploadResult&);
  static void prepareSceneGeometry(PreparedScene &prepared, const std::filesystem::path &sourcePath,
      std::string_view extension, std::stop_token stop,
      const std::function<void(std::string_view)> &progress,
      const std::function<void(std::string_view)> &profileStage,
      bool generateGeometryLods, const std::filesystem::path &derivedCacheDirectory,
      const std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>> &authoredLods = {});
  [[nodiscard]] static std::unique_ptr<PreparedDrawData> prepareDrawData(
      const container::geometry::dotbim::Model &model, std::stop_token stop,
      const std::function<void(std::string_view)> &progress = {},
      const std::function<void(std::string_view)> &profileStage = {},
      std::span<const BimElementBounds> cachedBounds = {},
      std::vector<BimElementBounds>* builtBounds = nullptr);
  void installDrawData(const container::geometry::dotbim::Model &model,
                       PreparedDrawData &prepared,
                       container::scene::SceneManager &sceneManager,
                       bool reuseIfcFederationMaterials);
  void installServiceRouteData(const geometry::dotbim::Model &model,
                               std::span<const uint32_t> sourceObjects,
                               uint32_t materialIndex);
  void clearServiceRouteData();
  [[nodiscard]] BimDrawFilterStateInputs drawFilterStateInputs() const;
  void rebuildSceneStatisticsCache();
  [[nodiscard]] BimPickHit pickRenderableObjectForDraws(
      const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
      double cursorX, double cursorY, bool includeOpaque,
      bool includeTransparent, bool sectionPlaneEnabled, glm::vec4 sectionPlane,
      bool skipNativeCurveStrokes, bool nativeCurveStrokesOnly, const BimDrawFilter *filter,
      const container::gpu::SceneClipState &boxClip,
      std::optional<uint32_t> visibleObjectIndex = {},
      MeasurementSurfaceHit *measurementSurface = nullptr) const;
  void uploadGeometry(std::span<const container::geometry::Vertex> vertices,
                      std::span<const uint32_t> indices,
                      std::optional<size_t> sourceIndexCount = std::nullopt);
  void uploadMeshletResidencyBuffers();
  void uploadVisibilityFilterBuffers();
  void destroyMeshletResidencyBuffers();
  void destroyVisibilityFilterBuffers();
  void
  writeMeshletResidencyDescriptorSet(VkBuffer cameraBuffer = VK_NULL_HANDLE,
                                     VkDeviceSize cameraBufferSize = 0,
                                     VkBuffer objectBuffer = VK_NULL_HANDLE,
                                     VkDeviceSize objectBufferSize = 0);
  void destroyMeshletResidencyComputeResources();
  void createViewportOcclusionResources(const std::filesystem::path &shaderDir);
  void destroyViewportOcclusionResources();
  void recordDrawCompactionUpdate(VkCommandBuffer cmd, bool viewportOcclusion);
  void createVisibilityFilterResources(const std::filesystem::path &shaderDir);
  void destroyVisibilityFilterComputeResources();
  void writeVisibilityFilterDescriptorSet();
  void resizeVisibilityFrames(uint32_t imageCount);
  void createDrawCompactionResources(const std::filesystem::path &shaderDir);
  void destroyDrawCompactionBuffers();
  void destroyDrawCompactionComputeResources();
  void destroyDrawCompactionBuffers(BimDrawCompactionSlotResources &slot);
  [[nodiscard]] bool drawCompactionSupported() const;
  [[nodiscard]] bool visibilityMaskReadyForDrawCompaction(uint32_t imageIndex) const;
  void invalidateDrawCompactionOutputs(bool requestDispatch);
  void ensureDrawCompactionCapacity(BimDrawCompactionSlot slot,
                                    size_t inputDrawCount,
                                    size_t outputCapacity);
  void writeDrawCompactionDescriptorSet(BimDrawCompactionSlot slot);
  void collectNativeDrawCommandsForObject(
      uint32_t objectIndex, BimGeometryKind geometryKind,
      const BimGeometryDrawLists &sourceLists,
      std::vector<DrawCommand> &outCommands) const;

  std::shared_ptr<container::gpu::VulkanDevice> device_;
  container::gpu::AllocationManager &allocationManager_;
  container::gpu::PipelineManager &pipelineManager_;
  std::string modelPath_{};
  std::filesystem::path loadedSourcePath_;
  std::vector<util::ContentFingerprint> modelSourceFingerprints_;
  std::optional<double> modelMetersPerRendererUnit_;
  std::string sensorLabelNamespace_;
  std::optional<double> sensorLabelMetersPerRendererUnit_;
  std::optional<robotics::SensorAppearanceSettings> sensorAppearance_;
  std::unique_ptr<robotics::BimSensorLabelMap> sensorLabels_;
  std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions_;
  container::geometry::ImportReport importReport_{};
  std::function<void(std::string_view)> loadProgressCallback_{};

  container::gpu::BufferSlice vertexSlice_{};
  container::gpu::BufferSlice indexSlice_{};
  container::gpu::AllocatedBuffer vertexBuffer_{};
  container::gpu::AllocatedBuffer indexBuffer_{};
  struct ObjectSnapshot {
    uint64_t revision{};
    bool temporal{};
  };
  std::vector<container::gpu::AllocatedBuffer> objectBuffers_;
  std::vector<ObjectSnapshot> objectSnapshots_;
  std::vector<uint64_t> objectRowRevisions_;
  uint32_t objectFrameCount_{1};
  size_t objectBufferCapacity_{0};
  uint64_t objectDataRevision_{0};
  uint64_t transformRevision_{0};
  uint64_t fullObjectRevision_{0};
  std::unique_ptr<BimMetadataCatalog> metadataCatalog_{};
  std::unique_ptr<BimMetadataIndex> metadataIndex_{};
  std::unique_ptr<BimDrawFilterState> drawFilterState_{};
  std::unique_ptr<BimStatisticsCache> statisticsCache_{};
  uint64_t statisticsRevision_{0};
  uint64_t visibilityFilterRevision_{0};

  std::vector<container::geometry::Vertex> vertices_{};
  std::vector<uint32_t> indices_{};
  std::unordered_map<uint32_t, std::vector<geometry::GeometryLodRange>> geometryLodRanges_;
  std::vector<uint32_t> selectedGeometryLods_;
  uint64_t geometryLodSelectionRevision_{};
  uint64_t geometryRevision_{0};
  container::scene::SceneAssetId geometryAssetId_{};
  glm::vec3 temporalRootTranslation_{0};
  uint64_t nextTemporalObjectId_{1};
  std::vector<container::gpu::ObjectData> objectData_{};
  BimObjectTransforms runtimeObjectTransforms_{};
  BimMetadataStorage elementMetadata_{};
  std::vector<container::geometry::dotbim::SpaceWithoutDrawableGeometry>
      spacesWithoutDrawableGeometry_;
  BimRelationshipGraph relationshipGraph_{};
  BimSpatialHierarchy spatialHierarchy_{};
  std::vector<DrawCommand> objectDrawCommands_{};
  std::vector<uint32_t> measurementSurfaceOccurrences_{};
  std::vector<uint32_t> sourceTopologyVertexIds_{};
  std::vector<uint32_t> objectDrawCommandOffsets_{};
  std::vector<uint32_t> objectDrawCommandCounts_{};
  BimSemanticColorMode semanticColorMode_{BimSemanticColorMode::Off};
  bool semanticColorIdsDirty_{true};
  std::vector<DrawCommand> opaqueDrawCommands_{};
  std::vector<DrawCommand> opaqueSingleSidedDrawCommands_{};
  std::vector<DrawCommand> opaqueWindingFlippedDrawCommands_{};
  std::vector<DrawCommand> opaqueDoubleSidedDrawCommands_{};
  std::vector<DrawCommand> transparentDrawCommands_{};
  std::vector<DrawCommand> transparentSingleSidedDrawCommands_{};
  std::vector<DrawCommand> transparentWindingFlippedDrawCommands_{};
  std::vector<DrawCommand> transparentDoubleSidedDrawCommands_{};
  BimGeometryDrawLists pointDrawLists_{};
  BimGeometryDrawLists curveDrawLists_{};
  BimGeometryDrawLists nativePointDrawLists_{};
  BimGeometryDrawLists nativeCurveDrawLists_{};
  BimGeometryDrawLists nativeCurveStrokeDrawLists_{};
  size_t meshletClusterCount_{0};
  std::vector<BimMeshletClusterMetadata> meshletClusters_{};
  std::vector<BimObjectLodStreamingMetadata> objectLodMetadata_{};
  BimOptimizedModelMetadata optimizedModelMetadata_{};
  BimDerivedCacheReport derivedCacheReport_{};
  container::gpu::AllocatedBuffer meshletClusterBuffer_{};
  container::gpu::AllocatedBuffer meshletObjectLodBuffer_{};
  container::gpu::AllocatedBuffer meshletResidencyBuffer_{};
  BimMeshletResidencyStats meshletResidencyStats_{};
  VkDescriptorSetLayout meshletResidencySetLayout_{VK_NULL_HANDLE};
  VkPipelineLayout meshletResidencyPipelineLayout_{VK_NULL_HANDLE};
  container::gpu::ComputePipeline meshletResidencyPipeline_{};
  VkDescriptorSetLayout viewportOcclusionSetLayout_{VK_NULL_HANDLE};
  VkPipelineLayout viewportOcclusionPipelineLayout_{VK_NULL_HANDLE};
  container::gpu::ComputePipeline viewportOcclusionPipeline_{};
  BimMeshletResidencySettings meshletResidencySettings_{};
  bool meshletResidencyDispatchPending_{false};
  uint64_t meshletResidencyRevision_{};
  std::vector<BimVisibilityGpuObjectMetadata> visibilityFilterMetadata_{};
  container::gpu::AllocatedBuffer visibilityFilterMetadataBuffer_{};
  BimVisibilityFilterPushConstants visibilityFilterSettings_{};
  BimVisibilityFilterStats visibilityFilterStats_{};
  VkDescriptorSetLayout visibilityFilterSetLayout_{VK_NULL_HANDLE};
  VkPipelineLayout visibilityFilterPipelineLayout_{VK_NULL_HANDLE};
  container::gpu::ComputePipeline visibilityFilterPipeline_{};
  VkDescriptorSetLayout drawCompactionSetLayout_{VK_NULL_HANDLE};
  VkPipelineLayout drawCompactionPipelineLayout_{VK_NULL_HANDLE};
  container::gpu::ComputePipeline drawCompactionPipeline_{};
  struct VisibilityFrame {
    VkDescriptorSet residencySet{};
    VkDescriptorSet filterSet{};
    VkDescriptorSet viewportOcclusionSet{};
    std::array<VkDescriptorSet, kBimDrawCompactionSlotCount> drawSets{};
    std::array<BimDrawCompactionSlotResources, kBimDrawCompactionSlotCount> draws{};
    BimGeometryDrawLists geometryLodDraws{};
    bool hasCoarseGeometryLods{};
    bool viewportCullingRequested{};
    bool viewportFrustumCurrent{};
    bool viewportOcclusionCurrent{};
    container::gpu::AllocatedBuffer mask{};
    VkBuffer camera{};
    VkBuffer objects{};
    VkDeviceSize cameraBytes{};
    VkDeviceSize objectBytes{};
    uint64_t maskRevision{};
    uint64_t compactionResidencyRevision{};
    bool residencyDescriptorsDirty{true};
    bool filterDescriptorsDirty{true};
    bool filterDispatchPending{};
    bool maskCurrent{};
    bool maskAllVisible{};
  };
  // The frame recorder selects one row before recording starts and joins
  // secondary workers before advancing this CPU-only recording index.
  VisibilityFrame& visibilityFrame() noexcept { return visibilityFrames_[visibilityImage_]; }
  const VisibilityFrame& visibilityFrame() const noexcept { return visibilityFrames_[visibilityImage_]; }
  void destroyVisibilityFrames() noexcept;
  void releaseVisibilityFrames(std::vector<VisibilityFrame>& frames) noexcept;
  std::vector<VisibilityFrame> visibilityFrames_{1};
  uint32_t visibilityImage_{};
  VkDescriptorPool visibilityDescriptorPool_{};
  BimFloorPlanOverlayData floorPlanGround_{};
  BimFloorPlanOverlayData floorPlanSourceElevation_{};
  struct FloorPlanFilterCache {
    uint64_t metadataRevision{};
    BimDrawFilter filter;
    std::shared_ptr<const std::vector<DrawCommand>> draws;
  };
  mutable std::array<FloorPlanFilterCache, 2> floorPlanFilterCache_;
  struct ServiceRouteRange {
    uint32_t sourceObjectIndex{};
    geometry::dotbim::ServiceRouteDiscipline discipline{};
    DrawCommand source{};
    DrawCommand projected{};
  };
  std::vector<ServiceRouteRange> serviceRouteRanges_;
  std::vector<glm::vec3> serviceRoutePoints_;
  std::vector<BimServiceRouteObjectInfo> serviceRouteObjectInfos_;
  BimServiceRouteStatistics serviceRouteStatistics_{};
  gpu::AllocatedBuffer serviceRouteVertexBuffer_{};
  gpu::AllocatedBuffer serviceRouteIndexBuffer_{};
  BimSectionClipCapDrawData sectionClipCapDrawData_{};
  BimCoordinationMarkerDrawData coordinationMarkerDrawData_{};
  BimSectionPlaneVisualDrawData sectionPlaneVisualDrawData_{};
  std::vector<container::geometry::Vertex> sectionClipCapVertices_{};
  std::vector<uint32_t> sectionClipCapIndices_{};
  container::gpu::AllocatedBuffer sectionClipCapVertexBuffer_{};
  container::gpu::AllocatedBuffer sectionClipCapIndexBuffer_{};
  BimSectionCapBuildOptions sectionClipCapBuildOptions_{};
  BimDrawFilter sectionClipCapFilter_{};
  uint64_t sectionClipCapMetadataRevision_{};
  bool sectionClipCapCacheValid_{false};
  std::vector<container::geometry::Vertex> coordinationMarkerVertices_{};
  std::vector<uint32_t> coordinationMarkerIndices_{};
  container::gpu::AllocatedBuffer coordinationMarkerVertexBuffer_{};
  container::gpu::AllocatedBuffer coordinationMarkerIndexBuffer_{};
  size_t coordinationMarkerGeometrySignature_{0};
  std::vector<container::geometry::Vertex> sectionPlaneVisualVertices_{};
  std::vector<uint32_t> sectionPlaneVisualIndices_{};
  container::gpu::AllocatedBuffer sectionPlaneVisualVertexBuffer_{};
  container::gpu::AllocatedBuffer sectionPlaneVisualIndexBuffer_{};
  size_t sectionPlaneVisualGeometrySignature_{0};
};

} // namespace container::renderer
