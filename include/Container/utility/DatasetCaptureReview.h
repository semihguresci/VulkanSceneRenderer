#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace container::dataset {

enum class CaptureReviewChannel { Rgb, Depth, ClassId, InstanceId, Normals };

struct CaptureReviewFrame {
  std::filesystem::path directory;
  std::string sampleId, sourceKind, split;
  uint32_t frameIndex{}, width{}, height{}, displayWidth{}, displayHeight{};
  double nearMeters{}, farMeters{};
  // Exact top-left, row-major values. Zero depth is the recorded invalid value.
  std::vector<float> depth;
  std::vector<uint32_t> classIds, instanceIds;
  // True for an observed depth of zero when the labels or ground truth show a surface.
  std::vector<bool> missingDepth;
  std::map<uint32_t, std::string> classNames;
  // RGBA8 display pixels in CaptureReviewChannel order. Normals may be absent.
  std::array<std::vector<std::byte>, 5> images;
};

[[nodiscard]] uint32_t captureReviewFrameCount(const std::filesystem::path& directory);
[[nodiscard]] CaptureReviewFrame loadCaptureReviewFrame(const std::filesystem::path& directory,
    uint32_t index, std::string sampleId = {});

// Shared between the instance ID display and its annotation overlay.
[[nodiscard]] std::array<uint8_t, 3> captureReviewIdColor(uint32_t id) noexcept;

} // namespace container::dataset
