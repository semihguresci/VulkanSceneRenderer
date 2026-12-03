#pragma once

#include "Container/robotics/PhotoRegistration.h"
#include "Container/utility/ContentFingerprint.h"

#include <filesystem>
#include <string>
#include <vector>

namespace container::util {

struct PhotoRegistrationAsset {
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  bool operator==(const PhotoRegistrationAsset&) const = default;
};

struct PhotoRegistrationDocument {
  PhotoRegistrationAsset photo;
  PhotoRegistrationAsset model;
  // Only the image grid, lens and clipping fields are part of a photo calibration.
  robotics::SensorCameraSettings calibration;
  std::vector<robotics::PhotoRegistrationPoint> points;
  // IFC occurrence labels or IDs, in the same order as the corresponding points.
  std::vector<std::string> landmarkIds;
  robotics::PhotoRegistrationFit fit;
  double inlierThresholdPixels{3.0};
};

// Registration paths are relative to the document when the files share a root.
// Load resolves them without opening the referenced files. Verify their bytes
// before applying the registration to a model or decoding a replacement photo.
[[nodiscard]] PhotoRegistrationDocument LoadPhotoRegistrationDocument(const std::filesystem::path& path);
void ValidatePhotoRegistrationAssets(const PhotoRegistrationDocument& document);
void SavePhotoRegistrationDocument(const std::filesystem::path& path, const PhotoRegistrationDocument& document);

} // namespace container::util
