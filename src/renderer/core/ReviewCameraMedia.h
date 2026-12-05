#pragma once

#include "Container/media/CameraSessionReader.h"
#include "Container/utility/ReviewProject.h"

#include <memory>
#include <stdexcept>
#include <utility>

namespace container::video { struct PlaybackSnapshot; }

namespace container::renderer {

struct PreparedReviewCameraAsset {
  util::ReviewSceneAsset asset;
  std::shared_ptr<const video::CameraSessionReader> catalog;
};

struct ReviewCameraAssetUnavailable : std::runtime_error {
  ReviewCameraAssetUnavailable(util::ReviewProjectSourceStatus reason, std::string message)
      : std::runtime_error(std::move(message)), status(reason) {}
  util::ReviewProjectSourceStatus status;
};

// An archive reference covers the finalized manifest, committed indexes, and
// their recorded media. Live profiles never enter the portable inventory.
[[nodiscard]] PreparedReviewCameraAsset prepareReviewCameraAsset(
    const std::filesystem::path&, std::stop_token = {});
[[nodiscard]] PreparedReviewCameraAsset openReviewCameraAsset(
    const util::ReviewSceneAsset&, std::stop_token = {});

[[nodiscard]] std::optional<int64_t> reviewCameraTimeNs(std::optional<int64_t> pts, video::TimeBase clock);
[[nodiscard]] std::optional<int64_t> reviewCameraPlaybackTimeNs(const video::PlaybackSnapshot& snapshot);

struct ReviewCameraSeekTarget {
  int64_t pts{};
  uint64_t nanosecondsAfterPts{};
};

[[nodiscard]] std::optional<ReviewCameraSeekTarget> reviewCameraSeekAt(int64_t ns, video::TimeBase clock);

} // namespace container::renderer
