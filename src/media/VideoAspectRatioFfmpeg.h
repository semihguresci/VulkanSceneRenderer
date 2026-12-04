#pragma once

#include "Container/media/VideoSampleAspectRatio.h"

#include <initializer_list>
#include <numeric>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
}

namespace container::video::detail {

inline VideoSampleAspectRatio decodedSampleAspectRatio(const AVFrame& frame,
    std::initializer_list<AVRational> sampleAspects) noexcept {
  for (const auto sar : sampleAspects) {
    if (sar.num > 0 && sar.den > 0 && av_image_check_sar(frame.width, frame.height, sar) >= 0) {
      const auto divisor = std::gcd(sar.num, sar.den);
      return {sar.num / divisor, sar.den / divisor};
    }
  }
  return {};
}

inline double decodedDisplayAspectRatio(const AVFrame& frame, std::initializer_list<AVRational> sampleAspects) noexcept {
  if (frame.width <= 0 || frame.height <= 0) return 0.0;
  return decodedSampleAspectRatio(frame, sampleAspects).displayAspect(frame.width, frame.height);
}

} // namespace container::video::detail
