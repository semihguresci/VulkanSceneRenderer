#include "Container/media/VideoHardware.h"
#include "Container/media/VideoHardwareTelemetry.h"

#include <charconv>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <nlohmann/json.hpp>

#if defined(CONTAINER_HAS_FFMPEG_HARDWARE) && CONTAINER_HAS_FFMPEG_HARDWARE
#include "Container/utility/VulkanDeviceUuid.h"
#include "VideoHardwareFfmpeg.h"

#include <algorithm>
#include <array>
#include <format>
#include <span>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/pixdesc.h>
#include <libavutil/version.h>
}
#endif

namespace container::video {
namespace {

std::string readEnvironment(const char* name) {
#ifdef _WIN32
  char* value{};
  size_t size{};
  const auto error = _dupenv_s(&value, &size, name);
  const std::unique_ptr<char, decltype(&std::free)> owned(value, &std::free);
  return error == 0 && value ? std::string(value) : std::string{};
#else
  const auto* value = std::getenv(name);
  return value ? std::string(value) : std::string{};
#endif
}

std::optional<uint32_t> deviceOrdinal(std::string_view input) {
  if (input.empty()) return 0;
  uint32_t ordinal{};
  const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), ordinal);
  if (error != std::errc{} || end != input.data() + input.size() || ordinal > 255) return std::nullopt;
  return ordinal;
}

} // namespace

VideoHardwareOptions configuredVideoHardware(VideoHardwareDirection direction) {
  const auto* modeKey = direction == VideoHardwareDirection::Decode ? "CONTAINER_VIDEO_DECODE" : "CONTAINER_VIDEO_ENCODE";
  const auto* deviceKey = direction == VideoHardwareDirection::Decode ?
      "CONTAINER_VIDEO_DECODE_DEVICE" : "CONTAINER_VIDEO_ENCODE_DEVICE";
  const auto mode = readEnvironment(modeKey);
  VideoHardwareOptions options;
  if (mode == "vulkan") options.backend = VideoHardwareBackend::Vulkan;
  else if (mode == "cuda") options.backend = VideoHardwareBackend::Cuda;
  else if (mode == "auto") options.backend = VideoHardwareBackend::Auto;
  else if (!mode.empty() && mode != "software") {
    options.configurationError = std::string(modeKey) + " accepts software, auto, vulkan or cuda.";
    return options;
  }
  if (options.backend != VideoHardwareBackend::Software) {
    options.device = readEnvironment(deviceKey);
    if (!deviceOrdinal(options.device)) {
      options = {};
      options.configurationError = std::string(deviceKey) + " requires a device ordinal from 0 to 255.";
    }
  }
  return options;
}

std::string_view videoHardwareBackendName(VideoHardwareBackend backend) noexcept {
  switch (backend) {
    case VideoHardwareBackend::Software: return "software";
    case VideoHardwareBackend::Auto: return "auto";
    case VideoHardwareBackend::Vulkan: return "vulkan";
    case VideoHardwareBackend::Cuda: return "cuda";
  }
  return "software";
}

nlohmann::json videoHardwareTelemetry(const VideoHardwareInfo& info) {
  nlohmann::json result{{"backend", videoHardwareBackendName(info.backend)}, {"device", info.device},
      {"reason", info.reason}, {"surfaceLimit", info.surfaceLimit}};
  if (!info.vulkanDeviceUuid.empty()) result["vulkanDeviceUuid"] = info.vulkanDeviceUuid;
  return result;
}

std::string videoHardwareLabel(const VideoHardwareInfo& info) {
  std::string label(videoHardwareBackendName(info.backend));
  if (!info.device.empty()) label += " · " + info.device;
  if (!info.reason.empty()) label += " · " + info.reason;
  return label;
}

#if defined(CONTAINER_HAS_FFMPEG_HARDWARE) && CONTAINER_HAS_FFMPEG_HARDWARE
namespace {

const AVHWDeviceContext* hardwareContext(const HardwareDevice& device) {
  return device.reference ? reinterpret_cast<const AVHWDeviceContext*>(device.reference->data) : nullptr;
}

std::string ffmpegError(int result) {
  std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
  return av_strerror(result, message.data(), message.size()) == 0 ? message.data() : "Unknown FFmpeg error";
}

void readVulkanDeviceIdentity(HardwareDevice& device, const AVVulkanDeviceContext& context) {
  if (!context.get_proc_addr) return;
  const auto properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      context.get_proc_addr(context.inst, "vkGetPhysicalDeviceProperties2"));
  if (properties2) {
    VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 details{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity};
    properties2(context.phys_dev, &details);
    device.name = details.properties.deviceName;
    device.vulkanDeviceUuid = gpu::formatPhysicalDeviceUuid(identity.deviceUUID);
    return;
  }

  const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
      context.get_proc_addr(context.inst, "vkGetPhysicalDeviceProperties"));
  if (properties) {
    VkPhysicalDeviceProperties details{};
    properties(context.phys_dev, &details);
    device.name = details.deviceName;
  }
}

std::optional<StdVideoH264ProfileIdc> h264Profile(int profile) {
  // FFmpeg uses the low byte for profile_idc and higher bits for constraints.
  if (profile < 0) return STD_VIDEO_H264_PROFILE_IDC_HIGH;
  switch (profile & 0xFF) {
    case STD_VIDEO_H264_PROFILE_IDC_BASELINE: return STD_VIDEO_H264_PROFILE_IDC_BASELINE;
    case STD_VIDEO_H264_PROFILE_IDC_MAIN: return STD_VIDEO_H264_PROFILE_IDC_MAIN;
    case STD_VIDEO_H264_PROFILE_IDC_HIGH: return STD_VIDEO_H264_PROFILE_IDC_HIGH;
    default: return {};
  }
}

HardwareVideoProfileCheck videoExtensionProblem(const AVVulkanDeviceContext& context, bool encode) {
  // FFmpeg retains the extensions it enabled when it created this logical
  // device. Physical availability alone cannot authorize a codec operation.
  const int count = context.nb_enabled_dev_extensions;
  if (count < 0 || count > 4096) return {"The FFmpeg Vulkan device reported an invalid extension count."};
  if (count && !context.enabled_dev_extensions) return {"The FFmpeg Vulkan device is missing its enabled extension list."};
  const std::span extensions(context.enabled_dev_extensions, static_cast<size_t>(count));
  if (std::ranges::any_of(extensions, [](const char* extension) { return !extension || !*extension; }))
    return {"The FFmpeg Vulkan device reported an invalid enabled extension entry."};

  const auto required = std::array{VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
      encode ? VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME : VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
      encode ? VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME : VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME};
  for (const std::string_view name : required) {
    if (std::ranges::none_of(extensions,
          [name](const char* extension) { return name == extension; })) {
      return {std::format("Missing Vulkan device extension {}.", name), true};
    }
  }
  return {};
}

std::optional<bool> hasVideoQueue(const AVVulkanDeviceContext& context, VkVideoCodecOperationFlagBitsKHR codec,
                                  VkQueueFlagBits requiredQueue) {
  // An incomplete queue inventory cannot rule out a compatible queue.
#if LIBAVUTIL_VERSION_MAJOR >= 60
  const std::span families(context.qf);
  if (context.nb_qf < 0 || static_cast<size_t>(context.nb_qf) > families.size()) return std::nullopt;
  if (context.nb_qf > 0) {
    const auto enabled = families.first(static_cast<size_t>(context.nb_qf));
    if (std::ranges::any_of(enabled, [=](const auto& queue) {
          return queue.num > 0 && (queue.flags & requiredQueue) && (queue.video_caps & codec);
        })) return true;
    if (std::ranges::any_of(enabled, [](const auto& queue) {
          return queue.idx < 0 || queue.num <= 0 || !queue.flags;
        })) return std::nullopt;
    return false;
  }
#endif
  const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(
      context.get_proc_addr(context.inst, "vkGetPhysicalDeviceQueueFamilyProperties2"));
  if (!query) return std::nullopt;
  uint32_t count{};
  query(context.phys_dev, &count, nullptr);
  if (!count || count > 256) return std::nullopt;
  std::vector<VkQueueFamilyVideoPropertiesKHR> video(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR});
  std::vector<VkQueueFamilyProperties2> queues(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
  for (size_t i = 0; i < queues.size(); ++i) queues[i].pNext = &video[i];
  query(context.phys_dev, &count, queues.data());
  if (count > queues.size()) return std::nullopt;
  for (size_t i = 0; i < count; ++i)
    if (queues[i].queueFamilyProperties.queueCount > 0 && (queues[i].queueFamilyProperties.queueFlags & requiredQueue) &&
        (video[i].videoCodecOperations & codec)) return true;
  if (count != queues.size() || std::ranges::any_of(queues, [](const auto& queue) {
        return queue.queueFamilyProperties.queueCount == 0;
      })) return std::nullopt;
  return false;
}

bool unsupportedVideoProfile(VkResult result) {
  return result == VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR ||
      result == VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR ||
      result == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR ||
      result == VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
}

std::optional<int> h264LevelNumber(StdVideoH264LevelIdc level) {
  // Vulkan stores enum ordinals. FFmpeg stores the numeric H.264 level_idc.
  constexpr std::array levels{10, 11, 12, 13, 20, 21, 22, 30, 31, 32,
                              40, 41, 42, 50, 51, 52, 60, 61, 62};
  const auto index = static_cast<size_t>(level);
  if (index >= levels.size()) return std::nullopt;
  return levels[index];
}

} // namespace

std::vector<VideoHardwareBackend> hardwareCandidates(const VideoHardwareOptions& options) {
  if (!options.configurationError.empty()) return {};
  switch (options.backend) {
    case VideoHardwareBackend::Auto: return {VideoHardwareBackend::Vulkan, VideoHardwareBackend::Cuda};
    case VideoHardwareBackend::Vulkan:
    case VideoHardwareBackend::Cuda: return {options.backend};
    case VideoHardwareBackend::Software: return {};
  }
  return {};
}

HardwareDevice openHardwareDevice(VideoHardwareBackend backend, const VideoHardwareOptions& options) {
  if (backend != VideoHardwareBackend::Vulkan && backend != VideoHardwareBackend::Cuda)
    return {.reason = "Select a Vulkan or CUDA media device."};
  const auto ordinal = deviceOrdinal(options.device);
  if (!ordinal)
    return {.reason = describeHardwareVideoFailure(backend, {}, "The media device ordinal is invalid.")};
  const auto type = backend == VideoHardwareBackend::Vulkan ? AV_HWDEVICE_TYPE_VULKAN : AV_HWDEVICE_TYPE_CUDA;
  // FFmpeg uses an auto-detected integer base for CUDA device strings. Pass
  // decimal text to both backends so leading zeros cannot select another GPU.
  const auto decimal = std::to_string(*ordinal);
  AVBufferRef* reference{};
  const int result = av_hwdevice_ctx_create(&reference, type, options.device.empty() ? nullptr : decimal.c_str(), nullptr, 0);
  HardwareDevice device{.reference = AvBufferRefPtr(reference)};
  const auto fallbackName = std::format("{} device {}", videoHardwareBackendName(backend), decimal);
  if (result < 0 || !device.reference) {
    device.reference.reset();
    device.reason = describeHardwareVideoFailure(backend, fallbackName, "Could not open the media device.", result);
    return device;
  }
  if (backend == VideoHardwareBackend::Vulkan) {
    const auto* vulkan = static_cast<const AVVulkanDeviceContext*>(hardwareContext(device)->hwctx);
    if (vulkan) readVulkanDeviceIdentity(device, *vulkan);
  }
  if (device.name.empty()) {
    device.name = fallbackName;
  }
  return device;
}

std::string describeHardwareVideoFailure(VideoHardwareBackend backend, std::string_view device,
                                          std::string_view operation, int ffmpegResult) {
  const auto name = videoHardwareBackendName(backend);
  std::string label(name);
  if (!device.empty()) {
    if (device.starts_with(name)) label = device;
    else label += std::format(" on {}", device);
  }
  auto message = std::format("{}. {}", label, operation);
  if (ffmpegResult < 0) message += std::format(" FFmpeg {} ({}).", ffmpegResult, ffmpegError(ffmpegResult));
  return message;
}

HardwareVideoProfileCheck checkHardwareVideoProfile(const HardwareDevice& device, VideoHardwareDirection direction,
                                                    const HardwareVideoProfile& profile) {
  const auto* context = hardwareContext(device);
  if (!context) return {device.reason.empty() ? "No media device is open." : device.reason};
  if (context->type != AV_HWDEVICE_TYPE_VULKAN) return {};
  const auto* vulkan = static_cast<const AVVulkanDeviceContext*>(context->hwctx);
  if (!vulkan || !vulkan->get_proc_addr || vulkan->phys_dev == VK_NULL_HANDLE)
    return {"The FFmpeg Vulkan device did not expose a capability query."};
  const bool encode = direction == VideoHardwareDirection::Encode;
  if (auto problem = videoExtensionProblem(*vulkan, encode); !problem.reason.empty())
    return problem;
  const auto operation = encode ? VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR : VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
  if (const auto queue = hasVideoQueue(*vulkan, operation,
          encode ? VK_QUEUE_VIDEO_ENCODE_BIT_KHR : VK_QUEUE_VIDEO_DECODE_BIT_KHR); !queue.value_or(false))
    return {encode ? "The selected Vulkan device has no H.264 encode queue." :
                     "The selected Vulkan device has no H.264 decode queue.", queue.has_value()};

  const auto capabilities = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(
      vulkan->get_proc_addr(vulkan->inst, "vkGetPhysicalDeviceVideoCapabilitiesKHR"));
  const auto formats = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR>(
      vulkan->get_proc_addr(vulkan->inst, "vkGetPhysicalDeviceVideoFormatPropertiesKHR"));
  if (!capabilities || !formats) return {"The selected Vulkan device does not expose video profile queries."};

  const auto* format = av_pix_fmt_desc_get(profile.pixelFormat);
  const auto h264 = h264Profile(profile.profile);
  if (profile.codec != AV_CODEC_ID_H264 || !h264 || profile.interlaced || !format ||
      format->nb_components != 3 || (format->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_HWACCEL)) ||
      format->log2_chroma_w != 1 || format->log2_chroma_h != 1 ||
      format->comp[0].depth != 8 || format->comp[1].depth != 8 || format->comp[2].depth != 8) {
    const bool knownProfile = profile.codec == AV_CODEC_ID_H264 && profile.profile >= 0 && format &&
        !(format->flags & AV_PIX_FMT_FLAG_HWACCEL) && profile.width && profile.height;
    return {.reason = "The Vulkan media path supports progressive 8-bit 4:2:0 H.264 Baseline, Main and High profiles.",
            .profileSpecific = knownProfile};
  }

  const VkVideoEncodeH264ProfileInfoKHR encodeProfile{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR,
      nullptr, *h264};
  const VkVideoDecodeH264ProfileInfoKHR decodeProfile{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR,
      nullptr, *h264, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
  const VkVideoProfileInfoKHR query{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR,
      encode ? static_cast<const void*>(&encodeProfile) : static_cast<const void*>(&decodeProfile),
      operation, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
      VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR};
  VkVideoDecodeH264CapabilitiesKHR decodeH264{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR,
      nullptr, STD_VIDEO_H264_LEVEL_IDC_INVALID};
  VkVideoEncodeH264CapabilitiesKHR encodeH264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
  VkVideoDecodeCapabilitiesKHR decodeCaps{VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, &decodeH264};
  VkVideoEncodeCapabilitiesKHR encodeCaps{VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &encodeH264};
  VkVideoCapabilitiesKHR caps{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
      encode ? static_cast<void*>(&encodeCaps) : static_cast<void*>(&decodeCaps)};
  if (const auto result = capabilities(vulkan->phys_dev, &query, &caps); result != VK_SUCCESS) {
    const bool rejected = unsupportedVideoProfile(result);
    return {std::format("The Vulkan device rejected the H.264 profile (VkResult {}).", static_cast<int>(result)),
        rejected, rejected};
  }
  if (!encode && profile.level > 0) {
    const auto maximum = h264LevelNumber(decodeH264.maxLevelIdc);
    if (!maximum) return {"The Vulkan profile did not report a valid maximum H.264 decode level."};
    // Level 1b can use level_idc 9, but lies between 1.0 and 1.1.
    // Vulkan has no distinct enum for it, so require a maximum of at least 1.1.
    const int requiredLevel = profile.level == 9 ? 11 : profile.level;
    if (requiredLevel > *maximum) {
      const auto requested = profile.level == 9 ? std::string("1b")
          : std::format("{}.{}", profile.level / 10, profile.level % 10);
      return {std::format("H.264 decode level {} exceeds the Vulkan profile's maximum level {}.{}.",
                          requested, *maximum / 10, *maximum % 10), true, true};
    }
  }
  if (profile.width < caps.minCodedExtent.width || profile.width > caps.maxCodedExtent.width ||
      profile.height < caps.minCodedExtent.height || profile.height > caps.maxCodedExtent.height) {
    const bool rejected = profile.width && profile.height && caps.minCodedExtent.width && caps.minCodedExtent.height &&
        caps.minCodedExtent.width <= caps.maxCodedExtent.width && caps.minCodedExtent.height <= caps.maxCodedExtent.height;
    return {std::format("Vulkan video extent {} × {} is outside the profile range {} × {} to {} × {}.",
        profile.width, profile.height, caps.minCodedExtent.width, caps.minCodedExtent.height,
        caps.maxCodedExtent.width, caps.maxCodedExtent.height), rejected, rejected};
  }

  const VkVideoProfileListInfoKHR profiles{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &query};
  const VkPhysicalDeviceVideoFormatInfoKHR formatQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profiles,
      static_cast<VkImageUsageFlags>(encode ? (VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT) :
                                             (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))};
  uint32_t count{};
  const auto formatCount = formats(vulkan->phys_dev, &formatQuery, &count, nullptr);
  if (formatCount != VK_SUCCESS || !count || count > 1024) {
    const bool rejected = (formatCount == VK_SUCCESS && count == 0) ||
        formatCount == VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR || unsupportedVideoProfile(formatCount);
    return {"No Vulkan video picture format supports the required host transfer.", rejected, rejected};
  }
  std::vector<VkVideoFormatPropertiesKHR> available(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
  const auto formatList = formats(vulkan->phys_dev, &formatQuery, &count, available.data());
  if (formatList != VK_SUCCESS || count > available.size()) {
    const bool rejected = formatList == VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR || unsupportedVideoProfile(formatList);
    return {"Vulkan video picture format enumeration failed.", rejected, rejected};
  }
  if (!std::ranges::any_of(std::span(available).first(count), [encode](const auto& entry) {
        return entry.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ||
            (!encode && entry.format == VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM);
      })) {
    const bool rejected = count == available.size();
    return {"The Vulkan profile has no supported 8-bit 4:2:0 transfer format.", rejected, rejected};
  }
  return {};
}

namespace {

std::string configureVulkanVideoImageFlags(AVHWFramesContext& frames, std::string_view direction) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 29, 100)
  auto* output = static_cast<AVVulkanFramesContext*>(frames.hwctx);
  if (output->img_flags || output->format[0] == VK_FORMAT_UNDEFINED ||
      output->format[1] != VK_FORMAT_UNDEFINED) {
    return {};
  }
  auto* chain = static_cast<const VkBaseInStructure*>(output->create_pnext);
  while (chain && chain->sType != VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR) {
    chain = chain->pNext;
  }
  if (!chain) return {};

  const auto* device = static_cast<const AVVulkanDeviceContext*>(frames.device_ctx->hwctx);
  const auto formats = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR>(
      device->get_proc_addr(device->inst, "vkGetPhysicalDeviceVideoFormatPropertiesKHR"));
  if (!formats) return std::format("The selected Vulkan device does not expose {} image format properties.", direction);

  constexpr VkImageUsageFlags videoUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
      VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
  const auto usage = static_cast<VkImageUsageFlags>(output->usage);
  const VkPhysicalDeviceVideoFormatInfoKHR query{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, chain, usage & videoUsage};
  uint32_t count{};
  if (formats(device->phys_dev, &query, &count, nullptr) != VK_SUCCESS || !count || count > 1024) {
    return std::format("Could not query Vulkan image flags for the negotiated {} profile.", direction);
  }
  std::vector<VkVideoFormatPropertiesKHR> available(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
  if (formats(device->phys_dev, &query, &count, available.data()) != VK_SUCCESS || count > available.size()) {
    return std::format("Could not enumerate Vulkan image flags for the negotiated {} profile.", direction);
  }

  // A nonzero value keeps libavutil from adding its generic aliasing and
  // mutable-format defaults to a profile that may not support those flags.
  constexpr VkImageCreateFlags configurable = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
      VK_IMAGE_CREATE_EXTENDED_USAGE_BIT | VK_IMAGE_CREATE_ALIAS_BIT;
  VkImageUsageFlags requiredUsage = usage;
  const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
      device->get_proc_addr(device->inst, "vkGetPhysicalDeviceFormatProperties2"));
  if (properties) {
    VkFormatProperties3 flags{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 supported{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &flags};
    properties(device->phys_dev, output->format[0], &supported);
    const bool linear = output->tiling == VK_IMAGE_TILING_LINEAR;
    const VkFormatFeatureFlags2 features =
        linear ? (flags.linearTilingFeatures | supported.formatProperties.linearTilingFeatures)
               : (flags.optimalTilingFeatures | supported.formatProperties.optimalTilingFeatures);
    // libavutil can add host transfer and other format usages when it
    // initializes the pool. Without EXTENDED_USAGE, those must also fit
    // the profile-specific format's usage mask.
    constexpr std::array optionalImageUsage{
        std::pair{VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT},
        std::pair{VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT},
        std::pair{VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT, VK_IMAGE_USAGE_SAMPLED_BIT},
        std::pair{VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT, VK_IMAGE_USAGE_STORAGE_BIT},
        std::pair{VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT, VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT},
    };
    for (const auto& [feature, bit] : optionalImageUsage) {
      if (features & feature) requiredUsage |= bit;
    }
  }
  for (const auto& entry : std::span(available).first(count)) {
    const VkImageCreateFlags flags = entry.imageCreateFlags & configurable;
    if (flags && entry.format == output->format[0] && entry.imageType == VK_IMAGE_TYPE_2D &&
        entry.imageTiling == output->tiling &&
        ((flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) || (entry.imageUsageFlags & requiredUsage) == requiredUsage)) {
      output->img_flags = flags;
      return {};
    }
  }
  return std::format("The negotiated Vulkan {} format has no compatible image creation flags.", direction);
#else
  (void)frames;
  (void)direction;
  return {};
#endif
}

} // namespace

std::string configureVulkanDecodeImageFlags(AVHWFramesContext& frames) {
  return configureVulkanVideoImageFlags(frames, "decode");
}

std::string configureVulkanH264EncodeFrames(AVHWFramesContext& frames, int profile) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 29, 100)
  struct EncodeProfile {
    explicit EncodeProfile(StdVideoH264ProfileIdc id)
        : codec{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR, &usage, id} {}

    VkVideoEncodeUsageInfoKHR usage{VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR};
    VkVideoEncodeH264ProfileInfoKHR codec;
    VkVideoProfileInfoKHR video{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, &codec,
        VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR};
    VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1, &video};
  };

  const auto id = h264Profile(profile);
  if (!id) return "The Vulkan device cannot configure this H.264 encode profile.";
  auto selected = std::make_unique<EncodeProfile>(*id);
  auto* output = static_cast<AVVulkanFramesContext*>(frames.hwctx);
  output->format[0] = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
  output->tiling = VK_IMAGE_TILING_OPTIMAL;
  output->usage = static_cast<decltype(output->usage)>(
      VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  // The pool can allocate images after codec open, so the profile chain
  // belongs to the last reference to the FFmpeg frames context.
  output->create_pnext = &selected->list;
  frames.user_opaque = selected.release();
  frames.free = [](AVHWFramesContext* context) { delete static_cast<EncodeProfile*>(context->user_opaque); };
  return configureVulkanVideoImageFlags(frames, "encode");
#else
  (void)frames;
  (void)profile;
  return "This FFmpeg build does not expose Vulkan encode image creation flags.";
#endif
}
#endif

} // namespace container::video
