#pragma once

#include <initializer_list>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
}

namespace container::video::detail {

inline double decodedDisplayAspectRatio(const AVFrame& frame, std::initializer_list<AVRational> sampleAspects) noexcept {
  if (frame.width <= 0 || frame.height <= 0) return 0.0;
  const double codedAspect = static_cast<double>(frame.width) / frame.height;
  for (const auto sar : sampleAspects) {
    if (sar.num > 0 && sar.den > 0 && av_image_check_sar(frame.width, frame.height, sar) >= 0)
      return codedAspect * av_q2d(sar);
  }
  return codedAspect;
}

} // namespace container::video::detail
