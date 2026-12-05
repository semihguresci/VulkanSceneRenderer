#pragma once

#include "VideoHardwareFfmpeg.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <new>
#include <stdexcept>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace container::video::detail {

class HardwareDecodeFailure : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Each codec owns its own device, decode pool and budget. Host frames do not
// retain device surfaces after transfer. Keep this object alive until all
// codec and frame references have been released.
class HardwareDecode {
 public:
  static constexpr uint32_t kSurfaceLimit = 32;

  void configure(AVCodecContext& context, const AVCodec& codec, const VideoHardwareOptions& options,
                 bool recoverOnProfileChange = false) {
    options_ = options;
    retainStartupDevice_ = recoverOnProfileChange;
    for (const auto backend : hardwareCandidates(options_)) {
      if (backend == VideoHardwareBackend::Software) continue;
      if (backend == VideoHardwareBackend::Vulkan && codec.id != AV_CODEC_ID_H264) {
        recordFailure("Vulkan decode supports progressive 8-bit 4:2:0 H.264.");
        continue;
      }
      const auto type = backend == VideoHardwareBackend::Vulkan ? AV_HWDEVICE_TYPE_VULKAN : AV_HWDEVICE_TYPE_CUDA;
      const auto* config = framesConfig(codec, type);
      if (!config) {
        recordFailure(std::string(videoHardwareBackendName(backend)) + " does not support this decoder.");
        continue;
      }
      candidates_.push_back({backend, config->pix_fmt});
    }
    if (!selectNext(context, true)) {
      info_.reason = options.configurationError.empty() ? std::move(attemptFailures_) : options.configurationError;
      suspendStartupVulkan();
      return;
    }
    attachCodec(context);
  }

  void useSoftware(std::string reason, std::string vulkanDeviceUuid = {}) {
    selectSoftware(std::move(reason), std::move(vulkanDeviceUuid));
    device_ = {};
    suspendStartupVulkan();
  }

  // The caller has drained and released the old codec and its frames.
  void suspendVulkan(std::string reason) { selectSoftware(std::move(reason), {}); }

  bool hasSuspendedVulkan() const noexcept {
    return backend_ == VideoHardwareBackend::Software && device_.reference;
  }

  void attachExistingVulkan(AVCodecContext& context) {
    attachCodec(context);
    if (backend_ != VideoHardwareBackend::Vulkan) nextCandidate_ = candidates_.size();
    backend_ = VideoHardwareBackend::Vulkan;
  }

  const VideoHardwareInfo& info() const noexcept { return info_; }
  bool enabled() const noexcept { return backend_ != VideoHardwareBackend::Software; }
  bool usesVulkan() const noexcept { return backend_ == VideoHardwareBackend::Vulkan; }

  std::string vulkanProfileRejection(const HardwareVideoProfile& profile) const {
    if (backend_ != VideoHardwareBackend::Vulkan && !hasSuspendedVulkan()) return {};
    auto check = checkHardwareVideoProfile(device_, VideoHardwareDirection::Decode, profile);
    return check.reason.empty() ? std::string{} :
        describeHardwareVideoFailure(VideoHardwareBackend::Vulkan, device_.name, check.reason);
  }

  void check(int result, const char* operation) const {
    if (backend_ == VideoHardwareBackend::Software) return;
    const bool failed = result < 0 && result != AVERROR(EAGAIN) && result != AVERROR_EOF;
    if (callbackFailure_) throw HardwareDecodeFailure(failure(callbackFailure_, failed ? result : 0));
    if (setupFailed_) throw HardwareDecodeFailure(attemptFailures_);
    if (failed) throw HardwareDecodeFailure(failure(operation, result));
  }

  // Transfer only a successfully decoded hardware frame. Keep the stream's
  // original timestamps, color metadata, packet correlation and side data.
  AVPixelFormat receive(AVFrame& frame) {
    if (backend_ == VideoHardwareBackend::Software) return static_cast<AVPixelFormat>(frame.format);
    check(0, "");
    if (!frame.hw_frames_ctx || frame.format != format_)
      throw HardwareDecodeFailure(failure("The decoder did not return the selected hardware frame format."));
    const auto pool = std::ranges::find_if(framePools_, [&](const auto& entry) {
      return entry.reference->buffer == frame.hw_frames_ctx->buffer;
    });
    if (pool == framePools_.end())
      throw HardwareDecodeFailure(failure("The decoder returned a frame from an unknown hardware surface pool."));
    const auto sourceFormat = pool->sourceFormat;
    if ((frame.flags & AV_FRAME_FLAG_CORRUPT) || frame.decode_error_flags)
      throw HardwareDecodeFailure(failure("The hardware decoder returned a corrupt frame."));
    const auto release = [](AVFrame* value) { av_frame_free(&value); };
    std::unique_ptr<AVFrame, decltype(release)> host(av_frame_alloc(), release);
    if (!host) throw HardwareDecodeFailure(failure("Could not allocate a host frame.", AVERROR(ENOMEM)));
    if (const int result = av_hwframe_transfer_data(host.get(), &frame, 0); result < 0)
      throw HardwareDecodeFailure(failure("Could not transfer the hardware-decoded frame for display.", result));
    if (const int result = av_frame_copy_props(host.get(), &frame); result < 0)
      throw HardwareDecodeFailure(failure("Could not copy the hardware-decoded frame metadata.", result));
    if (!sws_isSupportedInput(static_cast<AVPixelFormat>(host->format)))
      throw HardwareDecodeFailure(failure("The transferred hardware frame has no supported RGBA conversion."));
    // FFmpeg applies right/bottom cropping to hardware frames before return.
    // Left/top cropping remains pending until the frame is in host memory.
    if (host->crop_left || host->crop_top || host->crop_right || host->crop_bottom) {
      constexpr auto cropError = "The hardware transfer cannot preserve the software decoder's frame crop.";
      if (!preservesCropAlignment(*host, sourceFormat)) throw HardwareDecodeFailure(failure(cropError));
      if (const int result = av_frame_apply_cropping(host.get(), 0); result < 0)
        throw HardwareDecodeFailure(failure(cropError, result));
    }
    av_frame_unref(&frame);
    av_frame_move_ref(&frame, host.get());
    discardUnusedFramePools();
    if (info_.backend != backend_) {
      // Automatic mode has now produced a picture on its selected backend.
      startupVulkan_ = {};
      retainStartupDevice_ = false;
      info_.backend = backend_;
      info_.device = device_.name;
      info_.reason = attemptFailures_;
      info_.surfaceLimit = kSurfaceLimit;
    }
    return sourceFormat;
  }

 private:
  struct SurfaceReference {
    std::shared_ptr<std::atomic_uint32_t> inUse;
    AvBufferRefPtr buffer;
  };

  struct Candidate {
    VideoHardwareBackend backend;
    AVPixelFormat format;
  };
  struct FramePool {
    AvBufferRefPtr reference;
    AVPixelFormat sourceFormat;
  };

  struct StartupVulkan {
    HardwareDevice device;
    AVPixelFormat format{AV_PIX_FMT_NONE};
  };

  void retainStartupVulkan(HardwareDevice& device, AVPixelFormat format, const HardwareVideoProfileCheck& rejection) {
    if (retainStartupDevice_ && rejection.profileSpecific)
      startupVulkan_ = {std::move(device), format};
  }

  void suspendStartupVulkan() {
    if (startupVulkan_.device.reference) {
      device_ = std::move(startupVulkan_.device);
      format_ = startupVulkan_.format;
    }
    retainStartupDevice_ = false;
  }

  void selectSoftware(std::string reason, std::string vulkanDeviceUuid) {
    backend_ = VideoHardwareBackend::Software;
    framePools_.clear();
    inUse_.reset();
    info_.backend = VideoHardwareBackend::Software;
    info_.device.clear();
    info_.reason = std::move(reason);
    info_.surfaceLimit = 0;
    if (!vulkanDeviceUuid.empty()) info_.vulkanDeviceUuid = std::move(vulkanDeviceUuid);
    callbackFailure_ = nullptr;
    attemptFailures_.clear();
    setupFailed_ = false;
  }

  void attachCodec(AVCodecContext& context) {
    inUse_ = std::make_shared<std::atomic_uint32_t>(0);
    context.opaque = this;
    context.get_format = chooseFormat;
    context.get_buffer2 = getBuffer;
    // Disable FFmpeg frame threading so one budget covers the async device work.
    context.thread_count = 1;
    context.thread_type = 0;
  }

  std::string failure(std::string_view operation, int ffmpegResult = 0) const {
    return describeHardwareVideoFailure(backend_, device_.name, operation, ffmpegResult);
  }

  static bool preservesCropAlignment(const AVFrame& host, AVPixelFormat sourceFormat) {
    if (host.crop_left == 0 || host.format == sourceFormat) return true;
    const auto* source = av_pix_fmt_desc_get(sourceFormat);
    if (!source) return false;
    int step[4]{};
    av_image_fill_max_pixsteps(step, nullptr, source);
    // The aligned software crop requires 32-byte plane offsets. A transfer
    // layout such as NV12 can satisfy this at a smaller x than planar 4:2:0.
    for (int plane = 0; plane < 4 && step[plane]; ++plane) {
      const auto shift = plane == 1 || plane == 2 ? source->log2_chroma_w : 0;
      if (((host.crop_left >> shift) * static_cast<size_t>(step[plane])) % 32 != 0) return false;
    }
    return true;
  }

  void discardUnusedFramePools() {
    std::erase_if(framePools_, [](const auto& pool) { return av_buffer_get_ref_count(pool.reference.get()) == 1; });
  }

  static const AVCodecHWConfig* framesConfig(const AVCodec& codec, AVHWDeviceType type) {
    for (int index = 0; const auto* config = avcodec_get_hw_config(&codec, index); ++index)
      if (config->device_type == type && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX))
        return config;
    return nullptr;
  }

  void recordFailure(std::string_view reason) {
    if (reason.empty()) return;
    if (!attemptFailures_.empty()) attemptFailures_ += ' ';
    attemptFailures_ += reason;
  }

  static HardwareVideoProfile profile(const AVCodecContext& context, AVPixelFormat source) {
    return {.codec = context.codec_id, .profile = context.profile, .level = context.level, .pixelFormat = source,
            .width = static_cast<uint32_t>(context.coded_width > 0 ? context.coded_width : context.width),
            .height = static_cast<uint32_t>(context.coded_height > 0 ? context.coded_height : context.height),
            .interlaced = context.field_order != AV_FIELD_UNKNOWN && context.field_order != AV_FIELD_PROGRESSIVE};
  }

  bool selectNext(const AVCodecContext& context, bool preflight) {
    while (nextCandidate_ < candidates_.size()) {
      const auto candidate = candidates_[nextCandidate_++];
      auto device = openHardwareDevice(candidate.backend, options_);
      if (!device.reference) {
        recordFailure(device.reason);
        continue;
      }
      if (candidate.backend == VideoHardwareBackend::Vulkan)
        info_.vulkanDeviceUuid = std::move(device.vulkanDeviceUuid);
      if (preflight && candidate.backend == VideoHardwareBackend::Vulkan &&
          context.profile >= 0 && context.pix_fmt != AV_PIX_FMT_NONE &&
          context.width > 0 && context.height > 0) {
        const auto rejected = checkHardwareVideoProfile(device, VideoHardwareDirection::Decode, profile(context, context.pix_fmt));
        if (!rejected.reason.empty()) {
          recordFailure(describeHardwareVideoFailure(candidate.backend, device.name, rejected.reason));
          retainStartupVulkan(device, candidate.format, rejected);
          continue;
        }
      }
      backend_ = candidate.backend;
      format_ = candidate.format;
      device_ = std::move(device);
      return true;
    }
    return false;
  }

  bool setupFrames(AVCodecContext& context, const AVPixelFormat* choices) {
    if (backend_ == VideoHardwareBackend::Vulkan) {
      const auto rejected = checkHardwareVideoProfile(device_, VideoHardwareDirection::Decode, profile(context, context.sw_pix_fmt));
      if (!rejected.reason.empty()) {
        recordFailure(failure(rejected.reason));
        retainStartupVulkan(device_, format_, rejected);
        return false;
      }
    }
    while (*choices != AV_PIX_FMT_NONE && *choices != format_) ++choices;
    if (*choices == AV_PIX_FMT_NONE) {
      recordFailure(failure("The decoder does not support this stream profile or pixel format."));
      return false;
    }
    AVBufferRef* reference = nullptr;
    const auto parameters = avcodec_get_hw_frames_parameters(&context, device_.reference.get(), format_, &reference);
    AvBufferRefPtr frames(reference);
    if (parameters < 0 || !frames) {
      recordFailure(failure("The device cannot allocate decode surfaces for this stream profile.", parameters));
      return false;
    }
    auto* data = reinterpret_cast<AVHWFramesContext*>(frames->data);
    if (data->initial_pool_size > static_cast<int>(kSurfaceLimit)) {
      recordFailure(failure("The stream's initial hardware decode pool exceeds the surface limit."));
      return false;
    }
    if (backend_ == VideoHardwareBackend::Vulkan) {
      if (const auto problem = configureVulkanDecodeImageFlags(*data); !problem.empty()) {
        recordFailure(failure(problem));
        return false;
      }
    }
    if (const int result = av_hwframe_ctx_init(frames.get()); result < 0) {
      recordFailure(failure("Could not initialize the hardware decode surface pool.", result));
      return false;
    }
    // A reordered frame can still reference an earlier pool after get_format
    // negotiates new coded properties. Use the format of the frame's own pool.
    AvBufferRefPtr poolReference(av_buffer_ref(frames.get()));
    if (!poolReference) {
      recordFailure(failure("Could not retain the hardware decode surface pool.", AVERROR(ENOMEM)));
      return false;
    }
    discardUnusedFramePools();
    framePools_.push_back({std::move(poolReference), context.sw_pix_fmt});
    context.hw_frames_ctx = frames.release();
    checkedVulkanLevel_ = context.level;
    return true;
  }

  static AVPixelFormat chooseFormat(AVCodecContext* context, const AVPixelFormat* choices) noexcept {
    auto& state = *static_cast<HardwareDecode*>(context->opaque);
    try {
      do {
        if (state.setupFrames(*context, choices)) return state.format_;
        // FFmpeg repeats get_format without a format rejected by its codec
        // initialization. Before any frame is delivered, try the next backend
        // on this same access unit via its own HW_FRAMES_CTX.
      } while (state.info_.backend == VideoHardwareBackend::Software && state.selectNext(*context, false));
      state.setupFailed_ = true;
    } catch (...) {
      state.callbackFailure_ = "Could not configure the hardware decode profile.";
    }
    return AV_PIX_FMT_NONE;
  }

  static int getBuffer(AVCodecContext* context, AVFrame* frame, int flags) noexcept {
    auto& state = *static_cast<HardwareDecode*>(context->opaque);
    if (!context->hw_frames_ctx) return avcodec_default_get_buffer2(context, frame, flags);
    // A level-only SPS change can keep the existing hardware frame pool.
    // Check the new level before FFmpeg allocates and submits the next picture.
    if (state.backend_ == VideoHardwareBackend::Vulkan && context->level > 0 &&
        state.checkedVulkanLevel_ != context->level) {
      try {
        const auto rejected = checkHardwareVideoProfile(state.device_, VideoHardwareDirection::Decode,
                                                       profile(*context, context->sw_pix_fmt));
        if (!rejected.reason.empty()) {
          state.recordFailure(state.failure(rejected.reason));
          state.setupFailed_ = true;
          return AVERROR(EINVAL);
        }
        state.checkedVulkanLevel_ = context->level;
      } catch (...) {
        state.callbackFailure_ = "Could not check the changed H.264 decode level.";
        return AVERROR(EINVAL);
      }
    }
    if (state.inUse_->fetch_add(1, std::memory_order_relaxed) >= kSurfaceLimit) {
      state.inUse_->fetch_sub(1, std::memory_order_relaxed);
      state.callbackFailure_ = "The hardware decode surface limit was reached.";
      return AVERROR(ENOMEM);
    }
    const int allocated = avcodec_default_get_buffer2(context, frame, flags);
    if (allocated < 0 || !frame->buf[0]) {
      state.inUse_->fetch_sub(1, std::memory_order_relaxed);
      return allocated < 0 ? allocated : AVERROR(EINVAL);
    }
    auto* hold = new (std::nothrow) SurfaceReference{state.inUse_, {}};
    if (hold) {
      // Bound the outstanding device surfaces even when FFmpeg's backend
      // uses a growable pool. Returned AVFrame clones share this reference.
      auto* original = frame->buf[0];
      auto* bounded = av_buffer_create(original->data, original->size, freeSurface, hold, 0);
      if (bounded) {
        hold->buffer.reset(original);
        frame->buf[0] = bounded;
        return 0;
      }
      delete hold;
    }
    state.inUse_->fetch_sub(1, std::memory_order_relaxed);
    av_frame_unref(frame);
    return AVERROR(ENOMEM);
  }

  static void freeSurface(void* opaque, uint8_t*) noexcept {
    std::unique_ptr<SurfaceReference> hold(static_cast<SurfaceReference*>(opaque));
    hold->buffer.reset();
    hold->inUse->fetch_sub(1, std::memory_order_relaxed);
  }

  HardwareDevice device_;
  StartupVulkan startupVulkan_;
  VideoHardwareOptions options_;
  VideoHardwareInfo info_;
  std::vector<Candidate> candidates_;
  std::vector<FramePool> framePools_;
  size_t nextCandidate_{};
  VideoHardwareBackend backend_{VideoHardwareBackend::Software};
  AVPixelFormat format_{AV_PIX_FMT_NONE};
  int checkedVulkanLevel_{};
  std::shared_ptr<std::atomic_uint32_t> inUse_;
  const char* callbackFailure_{};
  std::string attemptFailures_;
  bool retainStartupDevice_{};
  bool setupFailed_{};
};

} // namespace container::video::detail
