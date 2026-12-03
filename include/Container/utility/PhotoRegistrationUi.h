#pragma once

#include "Container/robotics/PhotoRegistration.h"

#include <glm/vec2.hpp>
#include <glm/vec4.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace container::ui {

inline constexpr char kPhotoRegistrationWindow[] = "Site Photograph";

enum class PhotoRegistrationUiActionKind {
  LoadPhoto, LoadRegistration, SaveRegistration, SetCalibration,
  AddPair, RemovePair, SetCheckOnly, Solve, SetPreview,
};

struct PhotoRegistrationUiAction {
  PhotoRegistrationUiActionKind kind;
  std::string path;
  robotics::SensorCameraSettings calibration;
  glm::dvec2 pixel{};
  std::size_t pairIndex{};
  bool enabled{};
};

struct PhotoRegistrationUiPair {
  glm::dvec2 imagePixel{};
  std::string landmark;
  bool checkOnly{};
  std::optional<robotics::PhotoRegistrationResidual> residual;
};

struct PhotoRegistrationUiState {
  uint64_t imageGeneration{};
  uint64_t photoTextureId{};
  uint64_t previewTextureId{};
  uint32_t width{};
  uint32_t height{};
  std::string photoName;
  std::string pickedLandmark;
  std::string status;
  std::optional<robotics::SensorCameraSettings> calibration;
  std::vector<PhotoRegistrationUiPair> pairs;
  std::optional<double> inlierRmsPixels;
  std::optional<double> checkRmsPixels;
  std::size_t inlierCount{};
  bool statusIsError{};
  bool busy{};
  bool canPair{};
  bool hasPose{};
  bool preview{};
  // Rectified photograph bounds relative to the main ImGui viewport.
  glm::vec4 viewportPhotoRect{0, 0, 1, 1};
};

} // namespace container::ui
