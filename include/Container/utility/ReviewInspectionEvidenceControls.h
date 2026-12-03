#pragma once

#include "Container/utility/ReviewProject.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace container::ui {

enum class ReviewInspectionCameraStatus {
  Loading, Missing, Changed, Unavailable, Unsynchronized, Gap, Outside, Available
};

struct ReviewInspectionCameraFrame {
  std::uint64_t frameId{};
  std::size_t frameIndex{};
  std::uint32_t segmentOrdinal{};
  std::int64_t pts{}, durationPts{};
  std::int32_t timeBaseNumerator{}, timeBaseDenominator{};
  std::optional<std::int64_t> sessionNs, sessionEndNs, mediaNs, mediaEndNs;
};

struct ReviewInspectionCameraEvidence {
  ReviewInspectionCameraStatus status{ReviewInspectionCameraStatus::Unavailable};
  std::string detail;
  std::int64_t requestedNs{};
  bool sessionTime{}, hasClockMapping{};
  std::string clockDomain;
  std::optional<std::int64_t> sourceAnchorNs, sessionAnchorNs, availableStartNs, availableEndNs;
  std::optional<std::int64_t> firstSessionNs, endSessionNs, mediaEndNs;
  std::optional<std::int64_t> gapStartNs, gapEndNs;
  std::string gapReason;
  std::optional<ReviewInspectionCameraFrame> frame;
};

struct ReviewInspectionCameraCandidate {
  std::uint64_t tile{};
  // The host stamps the measurement ID only after an explicit selection.
  util::ReviewInspectionEvidence evidence;
  std::string label;
};

} // namespace container::ui
