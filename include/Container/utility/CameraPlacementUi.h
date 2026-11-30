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
};

struct CameraPlacementUiAction {
  CameraPlacementUiActionKind kind;
  std::size_t candidateIndex{};
  std::size_t sourceNode{};
  uint32_t instanceId{};
  std::string path;
  std::string name;
  robotics::SensorCameraSettings calibration;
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
};

struct CameraPlacementUiTarget {
  uint32_t instanceId{};
  std::string name;
  bool selected{};
};

struct CameraPlacementUiAuthoredCamera {
  std::size_t sourceNode{};
  std::string name;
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
};

}  // namespace container::ui
