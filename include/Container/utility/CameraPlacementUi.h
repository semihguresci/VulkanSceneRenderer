#pragma once

#include "Container/robotics/SensorCamera.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace container::ui {

inline constexpr char kCameraPlacementWindow[] = "Camera Placement";

enum class CameraPlacementUiActionKind {
  LoadLabels, LoadRecipe, SaveRecipe, ExportSensorSpec,
  AddViewportCamera, AddAuthoredCamera, RemoveCamera, SelectCamera, ToggleTarget,
  Evaluate, OverviewView, CameraView, EditCalibration,
  SelectGround, SelectSurface, SetSurfaceDate, SetIncludeSurface, SetCameraBudget, Optimize,
  SetWeightedLayout, EditTargetRequirement, SetCandidateIncluded, EvaluateAll, ExportLayout,
};

struct CameraPlacementUiAction {
  CameraPlacementUiActionKind kind;
  std::size_t candidateIndex{};
  std::size_t sourceNode{};
  uint32_t instanceId{};
  std::string path;
  std::string name;
  robotics::SensorCameraSettings calibration;
  bool enabled{};
  std::size_t cameraBudget{};
  double weight{1.0};
  double minimumPixelsPerMetre{};
  uint32_t requiredViews{1};
  double requiredFraction{1.0};
};

struct CameraPlacementUiResult {
  uint32_t instanceId{};
  uint64_t visiblePixels{};
  std::string status;
  std::string detail;
};

struct CameraPlacementUiCandidate {
  std::string name;
  robotics::SensorCameraSettings calibration;
  std::vector<CameraPlacementUiResult> results;
  bool includedInLayout{true};
};

struct CameraPlacementUiTarget {
  uint32_t instanceId{};
  std::string name;
  bool selected{};
  double weight{1.0};
  double minimumPixelsPerMetre{};
  uint32_t requiredViews{1};
  double requiredFraction{1.0};
};

struct CameraPlacementUiAuthoredCamera {
  std::size_t sourceNode{};
  std::string name;
};

struct CameraPlacementUiTerrainLayer {
  std::string key;
  std::string name;
  bool surface{};
};

struct CameraPlacementUiState {
  std::vector<CameraPlacementUiCandidate> candidates;
  std::vector<CameraPlacementUiTarget> targets;
  std::vector<CameraPlacementUiAuthoredCamera> authoredCameras;
  std::optional<std::size_t> activeCandidate;
  bool cameraView{};
  bool busy{};
  bool canEvaluate{};
  bool canAddViewport{};
  std::string status;
  bool statusIsError{};
  bool outdoor{};
  std::vector<CameraPlacementUiTerrainLayer> terrainLayers;
  std::string groundKey;
  std::string surfaceKey;
  std::string surfaceDate;
  bool includeSurface{};
  std::size_t cameraBudget{1};
  bool canOptimize{};
  std::vector<std::string> layoutRows;
  bool bim{};
  bool weightedLayout{};
  bool canEvaluateAll{};
  bool canExportLayout{};
  std::string evaluationProgress;
  std::string estimatedCompute;
};

}  // namespace container::ui
