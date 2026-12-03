#pragma once

#include "Container/renderer/core/SceneDataCapture.h"
#include "Container/robotics/BimSensorLabels.h"
#include "Container/robotics/OpticalFlow.h"
#include "Container/robotics/SensorCamera.h"
#include "Container/robotics/StereoCorrespondence.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace container::renderer {

struct EncodedSensorCameraFrame {
  struct FreeExr { void operator()(unsigned char* bytes) const noexcept; };
  std::unique_ptr<unsigned char, FreeExr> exr;
  size_t exrSize{};
  std::string metadataJson;

  [[nodiscard]] std::string_view exrBytes() const noexcept {
    return exr ? std::string_view(reinterpret_cast<const char*>(exr.get()), exrSize) : std::string_view{};
  }
};

// Inputs are aligned, top-left-origin host snapshots. RGBA is scene-linear
// FLOAT; alpha is ignored. Surface depths are already axial metric values.
// objectLabels is indexed by the low-field GPU object slot (pick value - 1),
// not by a source element. Every nonzero surface must have a valid BIM label.
// Output channels B/G/R/Z are FLOAT; InstanceID/SemanticID are exact UINT.
// Optional distortion pulls from the ideal inputs, using bilinear RGB and
// the nearest surface and labels at the same coordinate. With augmentation
// enabled, GroundTruthZ and the labels describe the same ideal surface even
// when observed Z is zero. Legacy captures use zero depth and labels for an
// invalid observation. Moving BIM records may include the committed REP-103
// deltas for this tick, in the dataset's moving entity order.
[[nodiscard]] EncodedSensorCameraFrame encodeSensorCameraFrame(
    std::span<const float> rgba, std::span<const SceneDataCapturePixel> surfaces,
    std::span<const robotics::BimSensorLabel> objectLabels,
    const robotics::SensorCameraSettings& settings, const robotics::SensorCameraFrame& frame,
    std::span<const glm::dmat4> movingBimWorldDeltas = {});

struct GltfSensorObjectLabel {
  uint32_t instanceId{};
  uint32_t classId{};
};

// Version-2 glTF frames use exact UINT InstanceID and ClassID channels.
// objectLabels is indexed by primary-scene GPU pick ID minus one. An
// unlabelled surface has zero IDs and retains its valid RGB and axial depth.
// Optional N.X, N.Y and N.Z FLOAT channels are G-buffer shading normals
// expressed in the same REP-103 world frame as worldFromCamera. Normals use
// the same nearest surface as labels, including through lens distortion.
[[nodiscard]] EncodedSensorCameraFrame encodeGltfSensorCameraFrame(
    std::span<const float> rgba, std::span<const SceneDataCapturePixel> surfaces,
    std::span<const GltfSensorObjectLabel> objectLabels,
    const robotics::SensorCameraSettings& settings, const robotics::SensorCameraFrame& frame,
    bool includeNormals);

// Stereo pairs store signed FLOAT disparity and exact UINT match status
// for each eye. Pair metadata carries both metric posed camera matrices.
[[nodiscard]] EncodedSensorCameraFrame encodeStereoCorrespondenceFrame(
    const robotics::StereoCorrespondence& correspondence, uint32_t width, uint32_t height,
    const robotics::SensorCameraFrame& left, const robotics::SensorCameraFrame& right);

// Keep the ideal, pre-augmentation depth and the same exact instance IDs
// used by the aligned RGB-D frame. A glTF surface may be unlabelled.
[[nodiscard]] std::vector<robotics::OpticalFlowSurfacePixel> captureOpticalFlowSurfaces(
    std::span<const SceneDataCapturePixel> surfaces,
    std::span<const robotics::BimSensorLabel> objectLabels);
[[nodiscard]] std::vector<robotics::OpticalFlowSurfacePixel> captureOpticalFlowSurfaces(
    std::span<const SceneDataCapturePixel> surfaces,
    std::span<const GltfSensorObjectLabel> objectLabels);

// Both directions share one calibrated, top-down image size. The forward
// grid starts at the earlier sample and the backward grid at the later one.
[[nodiscard]] EncodedSensorCameraFrame encodeOpticalFlowFrame(
    const robotics::OpticalFlow& flow, const robotics::SensorCameraSettings& settings,
    const robotics::SensorCameraFrame& from, const robotics::SensorCameraFrame& to);

} // namespace container::renderer
