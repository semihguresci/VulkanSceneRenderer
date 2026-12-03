#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace container::dataset {

struct CaptureReviewFrame;

struct CaptureReviewBox {
  uint32_t instanceId{}, classId{}, x{}, y{}, width{}, height{};
};

struct CaptureReviewOverlays {
  // Top-left, straight-alpha RGBA8 sRGB on the frame's display grid.
  std::vector<std::byte> maskRgba;
  // Pixel-edge extents on the full-resolution recording grid.
  std::vector<CaptureReviewBox> boxes;
};

// Verify the matching COCO image, visible masks and boxes from a completed
// Container annotation export against the recorded pixel IDs.
[[nodiscard]] CaptureReviewOverlays loadCaptureReviewOverlays(
    const std::filesystem::path& exportDirectory, const CaptureReviewFrame& frame);

} // namespace container::dataset
