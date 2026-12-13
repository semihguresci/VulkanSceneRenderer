#pragma once

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Container/app/GfxCapture.h"
#include "Container/common/CommonVulkan.h"
#include "Container/renderer/core/AssetStreamingDiagnostics.h"
#include "Container/renderer/effects/DisplayGrade.h"
#include "Container/renderer/effects/GaussianSplatFootprintFilter.h"
#include "Container/renderer/effects/OpenVdbVolumeSettings.h"
#include "Container/renderer/effects/ScreenReflectionSettings.h"
#include "Container/renderer/effects/VolumetricFogSettings.h"
#include "Container/renderer/lighting/DdgiSettings.h"
#include "Container/renderer/lighting/EnvironmentPresentation.h"
#include "Container/renderer/lighting/SkySettings.h"
#include "Container/renderer/lighting/DdgiVolumeFit.h"
#include "Container/renderer/pathtracing/ReferencePathLensSettings.h"
#include "Container/renderer/pathtracing/ReferencePathDisplayMode.h"
#include "Container/renderer/pathtracing/ReferenceGroundSettings.h"
#include "Container/renderer/pathtracing/ReferenceOidnSettings.h"
#include "Container/renderer/pathtracing/ReferenceRestirMode.h"
#include "Container/renderer/raytracing/RayShadowSettings.h"
#include "Container/renderer/temporal/TemporalState.h"
#include "Container/renderer/temporal/UpscaleMode.h"
#include "Container/renderer/core/SceneOptions.h"

namespace container::geometry::vdb { struct ImportOptions; }
namespace container::video { struct CameraFeedConfiguration; }
namespace container::robotics {
struct GltfSensorLabelMap;
struct GltfSensorObjectPoses;
struct SensorCameraPlayback;
class TwinReplay;
}

namespace container::app {

struct BimTwinHistoryOpen;

using renderer::kDefaultSceneModelToken;
using renderer::kDefaultSceneModelRelativePaths;

inline constexpr std::string_view kDefaultEnvironmentHdrRelativePath =
    "hdr/citrus_orchard_road_puresky_4k.exr";

// Runtime default for normal application startup. Tests can still exercise the
// diagnostic scene through kDefaultSceneModelToken without changing this path.
inline constexpr std::string_view kDefaultModelRelativePath =
    "models/validation/cornell_box_local_light.gltf";
inline constexpr float kDefaultAuthoredLocalLightEnvironmentIntensity = 0.0f;
inline constexpr float kDefaultAuthoredLocalLightDirectionalIntensity = 0.0f;
// This fixture tests direct-light occlusion. The artistic bounce approximation
// adds untraced radiance even to blocked receivers and would mask shadow errors.
inline constexpr float kDefaultAuthoredLocalLightBounceIntensity = 0.0f;
inline constexpr bool kDefaultAuthoredLocalLightBloomEnabled = false;
inline constexpr uint32_t kDefaultAuthoredLocalLightShadowLayerBudget = 24;

struct AppConfig {
  // Desktop flags are projected into value-only runtime configuration.
  operator renderer::AllocationOptions() const noexcept {
    return {assetMemoryBytes, assetUploadBytes};
  }
  operator renderer::SceneOptions() const {
    return {modelPath, importScale, gltfSceneIndex, maxSceneObjects, textureMemoryMiB,
            textureStreamingFallbackExtent, experimentalGltfLinkedAssets,
            experimentalGltfMaterials, experimentalOpacityMicromaps};
  }

  container::capture::Config gfxrecon{};
  uint32_t windowWidth{800};
  uint32_t windowHeight{600};
  uint32_t maxFramesInFlight{2};
  bool serializeGraphics{false};
  // Upper bound for the per-object SSBO. This is scene capacity, not a
  // draw-call budget.
  uint32_t maxSceneObjects{4096};
  // Aggregate decoded glTF image payloads per load; per-image limits remain
  // independent, and GPU mip/storage allocations can require additional memory.
  uint32_t textureMemoryMiB{container::material::kDefaultGltfTextureMemoryMiB};
  // Zero keeps the synchronous texture path. Streaming starts with a valid mip tail.
  uint32_t textureStreamingFallbackExtent{};
  uint32_t textureUploadChunkKiB{256};
  // Optional renderer-owned scene asset residency and staging caps in bytes.
  uint64_t assetMemoryBytes{};
  uint64_t assetUploadBytes{};
  std::filesystem::path assetCacheDirectory;
  container::renderer::AssetStreamingOverlay assetStreamingOverlay{};
  bool enableValidationLayers{false};
  bool enableRayQueries{true};
  bool experimentalOpacityMicromaps{false};
  container::renderer::RayShadowSettings rayShadows{};
  container::renderer::DdgiSettings ddgi{};
  bool automaticRaySurfaceBudget{true};
  // Explicit preset operations only; no implicit loading changes defaults.
  std::string ddgiPresetPath{};
  std::string ddgiSavePresetPath{};
  std::string ddgiDetailNode{};
  uint32_t ddgiDetailProbeBudget{512};
  bool ddgiFitScene{false};
  container::renderer::DdgiVolumeFitOptions ddgiFit{};
  bool enableGui{true};
  std::filesystem::path editorLayoutPath;
  bool gpuHierarchyTransforms{false};
  uint32_t pathSamplesPerFrame{1},pathSampleLimit{65536},pathMaxBounces{8},pathSeed{1};
  std::vector<uint32_t> pathSampleSeries{};
  float pathTargetMs{};
  float pathFireflyClamp{};
  container::renderer::ReferencePathDisplayMode pathDisplay{};
  container::renderer::ReferenceRestirMode pathRestir{};
  container::renderer::ReferencePathLensSettings pathLens{};
  container::renderer::ReferenceGroundSettings pathGround{};
  container::renderer::ReferenceOidnSettings pathOidn{};
  std::filesystem::path nativeRayCacheDirectory;
  bool resetNativeRayCache{false};
  bool physicsDemo{false};
  bool windowVisible{true};
  bool windowDecorated{true};
  uint32_t msaaSamples{1};
  uint32_t areaShadowQuality{2};
  uint32_t areaLightingMode{1};
  uint32_t areaLightSampleCount{25};
  bool areaEmitterDebug{false};
  container::temporal::Settings taa{};
  container::renderer::UpscaleSelection upscaling{};
  container::renderer::ScreenReflectionMode screenReflections{};
  bool screenReflectionRayFallback{};
  bool screenReflectionHistory{true};
  container::renderer::VolumetricFogSettings volumetricFog{};
  container::renderer::GaussianSplatFootprintFilter gaussianSplatFilter{};
  uint32_t taaResetFrame{0};
  std::string renderTechnique{"deferred-raster"};
  std::string displayModeOverride{};
  std::string modelPath{std::string(kDefaultModelRelativePath)};
  float importScale{1.0f};
  std::string bimModelPath{};
  std::string reviewProjectPath{};
  std::string saveReviewProjectPath{};
  std::string reviewRecoveryDirectory{};
  std::filesystem::path a2uiReplayPath;
  float bimImportScale{1.0f};
  std::string vdbVolumePath{};
  std::vector<std::string> vdbAdditionalVolumePaths{};
  std::string vdbSequenceDirectory{};
  float vdbSequenceFps{24.0f};
  float vdbSequenceSpeed{1.0f};
  uint32_t vdbSequenceStartFrame{0};
  uint32_t vdbSequenceCacheMiB{512};
  bool vdbSequenceLoop{true};
  bool vdbSequencePaused{false};
  bool vdbSequenceAsync{false};
  bool vdbSparse{false};
  std::string vdbGridName{};
  std::string vdbTemperatureGridName{};
  uint32_t vdbVolumeResolution{128};
  container::renderer::OpenVdbVolumeSettings vdbVolumeSettings{};
  float vdbVolumeImportScale{1.0f};
  // Immutable per-load scalar/standard-point or explicit vector/slice/native-
  // point preview settings, shared safely with asynchronous model requests.
  std::shared_ptr<const container::geometry::vdb::ImportOptions> vdbModelOptions;
  std::string screenshotCapturePath{};
  bool screenshotViewportOnly{false};
  bool screenshotSceneData{false};
  bool offscreenCapture{false};
  std::shared_ptr<const container::robotics::SensorCameraPlayback> sensorCameraPlayback;
  std::shared_ptr<const container::robotics::GltfSensorLabelMap> sensorGltfLabels;
  std::shared_ptr<const container::robotics::GltfSensorObjectPoses> sensorGltfObjectPoses;
  bool sensorIncludeNormals{false};
  std::filesystem::path sensorGltfLabelTemplate;
  std::filesystem::path sensorDatasetPath;
  std::filesystem::path sensorBenchmarkPath;
  std::filesystem::path reviewDatasetDirectory;
  std::filesystem::path reviewAnnotationsDirectory;
  std::string sensorSourceNamespace;
  std::optional<double> sensorMetersPerRendererUnit;
  std::shared_ptr<const container::robotics::TwinReplay> bimTwinReplay;
  std::shared_ptr<const BimTwinHistoryOpen> bimTwinHistory;
  std::filesystem::path bimTwinRecordingPath;
  std::filesystem::path bimTwinFollowPath;
  std::optional<uint64_t> bimTwinStartNanoseconds;
  std::filesystem::path liveRobotSensorPath;
  std::shared_ptr<const container::video::CameraFeedConfiguration> liveCameras;
  std::filesystem::path cameraSessionPath;
  bool gpuHardwareTelemetry{false};
  // Export the initialized scene (or final capture-sequence scene) on exit.
  std::string sceneExportPath{};
  bool sceneExportKeepLinks{false};
  int gltfMaterialVariant{-1};
  int gltfAnimationClip{-1};
  int gltfCameraNode{-1};
  int gltfSceneIndex{-1};
  bool experimentalGltfLinkedAssets{false};
  bool experimentalGltfMaterials{false};
  float geometryLodErrorPixels{0.0f};
  uint32_t geometryUploadChunkKiB{1024};
  double gltfAnimationTime{0};
  double gltfAnimationSpeed{1};
  bool gltfAnimationPlaying{true};
  bool gltfAnimationLoop{true};
  std::string temporalCaptureSequencePath{};
  // Versioned ASL observation replay, rendered in image XY (nonmetric Z).
  std::string aslPosePath{};
  float aslPoseSpeed{1.0f};
  uint32_t aslPoseStartMs{0};
  bool aslPoseLoop{true};
  bool aslHandKinematics{false};
  float aslHandAspectRatio{1.0f};
  float aslHandAngularVelocity{12.0f};
  std::string aslHandReportPath{};
  uint32_t screenshotWarmupFrames{8};
  uint32_t screenshotCaptureFrame{9};
  float screenshotFixedTimestepSeconds{1.0f / 60.0f};
  bool hasCameraOverride{false};
  std::array<float, 3> cameraPosition{0.0f, 0.0f, 3.0f};
  std::array<float, 3> cameraTarget{0.0f, 0.0f, 0.0f};
  float cameraVerticalFovDegrees{60.0f};
  bool autoExposure{false};
  bool hasManualExposureOverride{false};
  float manualExposure{0.25f};
  container::renderer::DisplayGrade displayGrade{};
  bool hasEnvironmentIntensityOverride{false};
  float environmentIntensity{1.0f};
  std::string environmentPath;
  container::renderer::EnvironmentPresentation environmentPresentation{};
  container::renderer::SkySettings sky{};
  bool useGltfSky{false};
  bool hasDirectionalIntensityOverride{false};
  float directionalIntensity{2.0f};
  bool hasBounceIntensityOverride{false};
  float bounceIntensity{1.0f};
  bool hasDirectionalDirectionOverride{false};
  std::array<float, 3> directionalDirection{-0.45f, -1.0f, -0.3f};
  bool hasDirectionalColorOverride{false};
  std::array<float, 3> directionalColor{1.0f, 0.96f, 0.9f};
  bool hasBloomEnabledOverride{false};
  bool bloomEnabled{true};
  std::vector<const char*> validationLayers{"VK_LAYER_KHRONOS_validation"};
  std::vector<const char*> deviceExtensions{
      VK_KHR_SWAPCHAIN_EXTENSION_NAME,
      VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
      VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME};
  std::vector<const char*> optionalDeviceExtensions{
      VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME};
};

[[nodiscard]] inline AppConfig DefaultAppConfig() { return AppConfig{}; }

[[nodiscard]] inline bool IsDefaultAuthoredLocalLightScene(
    std::string_view modelPath) {
  std::string normalized(modelPath);
  for (char &ch : normalized) {
    if (ch == '\\') {
      ch = '/';
      continue;
    }
    ch = static_cast<char>(
        std::tolower(static_cast<unsigned char>(ch)));
  }

  constexpr std::array<std::string_view, 2> targets{
      kDefaultModelRelativePath,
      "models/validation/cornell_box_yellow_area_light.gltf"};
  for (const auto target : targets) {
    if (normalized == target)
      return true;
    if (normalized.size() > target.size()) {
      const size_t offset = normalized.size() - target.size();
      if (normalized[offset - 1] == '/' &&
          normalized.compare(offset, target.size(), target) == 0)
        return true;
    }
  }
  return false;
}

}  // namespace container::app
