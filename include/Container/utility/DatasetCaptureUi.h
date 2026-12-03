#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace container::dataset {
enum class CaptureReviewChannel;
struct CaptureReviewFrame;
struct CaptureReviewOverlays;
}

namespace container::ui {

// Store one range per recipe source. The review list resolves only visible rows.
struct CaptureSampleRange {
  uint32_t first{}, count{};
  std::string sourceId;
};

[[nodiscard]] inline std::string captureSampleId(const std::vector<CaptureSampleRange>& ranges, uint32_t ordinal) {
  auto first = ranges.begin();
  auto last = ranges.end();
  while (first != last) {
    const auto middle = first + (last - first) / 2;
    if (ordinal < middle->first) last = middle;
    else if (ordinal - middle->first >= middle->count) first = middle + 1;
    else return middle->sourceId + ':' + std::to_string(ordinal - middle->first);
  }
  return {};
}

struct DatasetCaptureState {
  std::filesystem::path savedRecipe, jobRecipe, output, logPath;
  std::string jobPhase, jobStatus, currentSample;
  uint32_t completed{}, total{};
  bool jobBusy{}, running{}, cancelling{}, canResume{};

  std::filesystem::path reviewDirectory, annotationsDirectory;
  std::string reviewStatus, annotationsStatus;
  std::shared_ptr<const std::vector<CaptureSampleRange>> reviewRanges;
  uint32_t frameCount{}, selectedFrame{};
  bool reviewBusy{}, reviewFromBatch{};
  dataset::CaptureReviewChannel channel{};
  std::shared_ptr<const dataset::CaptureReviewFrame> frame;
  std::shared_ptr<const dataset::CaptureReviewOverlays> overlays;
  uint64_t imageTextureId{}, maskTextureId{};
};

struct DatasetCaptureRequest {
  enum class Command {
    Start, Resume, OpenBatch, Cancel, ReviewBatch, OpenRecording, SelectFrame, SetChannel,
    LoadAnnotations, ClearAnnotations,
  };
  Command command{};
  std::filesystem::path directory, recipe;
  uint32_t ordinal{};
  dataset::CaptureReviewChannel channel{};
};

struct DatasetCapturePanelState;

} // namespace container::ui
