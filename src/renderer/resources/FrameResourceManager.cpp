#include "Container/renderer/resources/FrameResourceManager.h"

#include "Container/common/CommonVMA.h"
#include "Container/renderer/bim/BimLightingOverlayRecorder.h"
#include "Container/renderer/core/RendererMsaa.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/forward/ForwardRasterResourceBridge.h"
#include "Container/renderer/lighting/SubmittedUploadWait.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/Logger.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace container::renderer {

namespace {

constexpr RenderTechniqueId kDeferredRasterTechnique =
    RenderTechniqueId::DeferredRaster;
constexpr RenderTechniqueId kForwardRasterTechnique =
    RenderTechniqueId::ForwardRaster;
constexpr uint32_t kOpaqueReceiverIdBinding = 27;
constexpr uint32_t kSceneRefractionColorBinding = 28;
constexpr uint32_t kSceneRefractionDepthBinding = 29;
constexpr uint32_t kSceneRefractionAvailabilityBinding = 30;
constexpr VkImageUsageFlags kOpaqueReceiverIdUsage =
    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

void bindOpaqueReceiverIdView(VkDevice device, VkDescriptorSet set, VkImageView view) {
  const VkDescriptorImageInfo image{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
      set, kOpaqueReceiverIdBinding, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &image};
  vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

void bindSceneRefraction(VkDevice device, const FrameResources& frame, VkImageView fallbackDepth) {
  const VkDescriptorImageInfo color{VK_NULL_HANDLE,
      frame.sceneRefractionSnapshotBound ? frame.sceneRefractionColor.view : frame.albedo.view,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  const VkDescriptorImageInfo depth{VK_NULL_HANDLE,
      frame.sceneRefractionDepthBound ? frame.depthSamplingViewMsaa : fallbackDepth,
      frame.sceneRefractionDepthBound ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  const VkDescriptorBufferInfo availability{frame.sceneRefractionAvailability.buffer, 0, 16};
  const std::array writes{
      VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = frame.lightingDescriptorSet, .dstBinding = kSceneRefractionAvailabilityBinding,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
          .pBufferInfo = &availability},
      VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = frame.lightingDescriptorSet, .dstBinding = kSceneRefractionColorBinding,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &color},
      VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = frame.lightingDescriptorSet, .dstBinding = kSceneRefractionDepthBinding,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &depth},
  };
  vkUpdateDescriptorSets(device, depth.imageView ? 3u : 2u, writes.data(), 0, nullptr);
}

constexpr std::array<std::string_view, 6> kForwardRasterSharedImageNames = {
    "depth-stencil", "depth-sampling-view", "scene-color", "pick-id",
    "pick-depth", "oit-head-pointers"};
constexpr std::array<std::string_view, 3> kForwardRasterSharedBufferNames = {
    "oit-node-buffer", "oit-counter-buffer", "oit-metadata-buffer"};
constexpr std::array<std::string_view, 3>
    kForwardRasterSharedDescriptorSetNames = {
        "frame-lighting-descriptor-set", "post-process-descriptor-set",
        "oit-descriptor-set"};
constexpr std::array<std::string_view, 4>
    kForwardRasterSharedFramebufferNames = {
        "depth-prepass-framebuffer", "bim-depth-prepass-framebuffer",
        "transparent-pick-framebuffer",
        "transform-gizmo-framebuffer"};

template <std::size_t N>
bool containsName(const std::array<std::string_view, N>& names,
                  std::string_view name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

FrameImageBinding frameImageBinding(VkImage image, VkImageView view,
                                    VkFormat format, VkExtent2D extent,
                                    VkImageUsageFlags usage,
                                    VkSampleCountFlagBits samples =
                                        VK_SAMPLE_COUNT_1_BIT) {
  return {.image = image,
          .view = view,
          .format = format,
          .extent = {extent.width, extent.height, 1},
          .usage = usage,
          .samples = samples};
}

FrameImageBinding frameImageBinding(const AttachmentImage& image,
                                    VkExtent2D extent,
                                    VkImageUsageFlags usage) {
  return frameImageBinding(image.image, image.view, image.format, extent,
                           usage, image.samples);
}

FrameBufferBinding frameBufferBinding(VkBuffer buffer, VkDeviceSize size,
                                      VkBufferUsageFlags usage) {
  return {.buffer = buffer, .size = size, .usage = usage};
}

FrameFramebufferBinding frameFramebufferBinding(RenderingTargetHandle framebuffer,
                                                RenderingPassHandle renderPass,
                                                VkExtent2D extent,
                                                uint32_t attachmentCount) {
  return {.framebuffer = framebuffer,
          .renderPass = renderPass,
          .extent = extent,
          .attachmentCount = attachmentCount};
}

}  // namespace

struct FrameResourceManager::PreparedAuxiliaryBindings::State {
  struct Frame {
    VkDescriptorSet set{VK_NULL_HANDLE};
    VkDescriptorSet msaaSet{VK_NULL_HANDLE};
    std::array<VkDescriptorImageInfo,2> images{};
    std::array<VkDescriptorImageInfo,2> msaaImages{};
  };
  const FrameResourceManager* owner{};
  std::shared_ptr<const uint8_t> identity;
  uint64_t epoch{};
  VkDescriptorPool pool{VK_NULL_HANDLE};
  VkDescriptorSetLayout layout{VK_NULL_HANDLE};
  bool anisotropyFallback{},diffuseFallback{};
  bool anisotropyMsaaFallback{},diffuseMsaaFallback{};
  std::vector<Frame> frames;
};

FrameResourceManager::PreparedAuxiliaryBindings::PreparedAuxiliaryBindings() noexcept=default;
FrameResourceManager::PreparedAuxiliaryBindings::~PreparedAuxiliaryBindings()=default;
FrameResourceManager::PreparedAuxiliaryBindings::PreparedAuxiliaryBindings(
    PreparedAuxiliaryBindings&&) noexcept=default;
FrameResourceManager::PreparedAuxiliaryBindings& FrameResourceManager::PreparedAuxiliaryBindings::operator=(
    PreparedAuxiliaryBindings&&) noexcept=default;
FrameResourceManager::PreparedAuxiliaryBindings::operator bool() const noexcept {
  return state_ && state_->owner;
}

FrameResourceManager::PreparedAuxiliaryBindings FrameResourceManager::prepareAuxiliaryBindings(
    std::span<const VkImageView> anisotropyViews,
    std::span<const VkImageView> diffuseTransmissionViews,
    std::span<const VkImageView> anisotropyMsaaViews,
    std::span<const VkImageView> diffuseTransmissionMsaaViews) const {
  if(!device_ || device_->device()==VK_NULL_HANDLE || !lightingPool_ || !lightingLayout_ ||
      frames_.empty() || frames_.size()>64 || descriptorBindingEpoch_==UINT64_MAX)
    throw std::invalid_argument("Auxiliary scene bindings require an initialized bounded frame table");
  if((!anisotropyViews.empty() && anisotropyViews.size()!=frames_.size()) ||
      (!diffuseTransmissionViews.empty() && diffuseTransmissionViews.size()!=frames_.size()) ||
      (!anisotropyMsaaViews.empty() && anisotropyMsaaViews.size()!=frames_.size()) ||
      (!diffuseTransmissionMsaaViews.empty() && diffuseTransmissionMsaaViews.size()!=frames_.size()))
    throw std::invalid_argument("Auxiliary image views must be empty or cover every frame");
  const auto auxiliaryView = [](std::span<const VkImageView> views, size_t index, VkImageView fallback) {
    return views.empty() ? fallback : views[index];
  };
  // Validate the complete table before copying any prepared rows.
  for(size_t i=0;i<frames_.size();++i) {
    const auto& frame = frames_[i];
    if(!frame.lightingDescriptorSet || !auxiliaryView(anisotropyViews, i, frame.normal.view) ||
        !auxiliaryView(diffuseTransmissionViews, i, frame.normal.view) ||
        (frame.lightingMsaaDescriptorSet &&
         (!auxiliaryView(anisotropyMsaaViews, i, frame.normalMsaa.view) ||
          !auxiliaryView(diffuseTransmissionMsaaViews, i, frame.normalMsaa.view))))
      throw std::invalid_argument("Auxiliary binding contains a null descriptor set or image view");
  }
  PreparedAuxiliaryBindings result;
  result.state_=std::make_unique<PreparedAuxiliaryBindings::State>();
  auto& state=*result.state_;
  state.owner=this;state.identity=descriptorBindingOwner_;state.epoch=descriptorBindingEpoch_;
  state.pool=lightingPool_;state.layout=lightingLayout_;
  state.anisotropyFallback=anisotropyViews.empty();state.diffuseFallback=diffuseTransmissionViews.empty();
  state.anisotropyMsaaFallback=anisotropyMsaaViews.empty();state.diffuseMsaaFallback=diffuseTransmissionMsaaViews.empty();
  state.frames.reserve(frames_.size());
  for(size_t i=0;i<frames_.size();++i) {
    const auto& frame = frames_[i];
    PreparedAuxiliaryBindings::State::Frame row;
    row.set=frame.lightingDescriptorSet;
    row.images[0]={VK_NULL_HANDLE,auxiliaryView(anisotropyViews, i, frame.normal.view),
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    row.images[1]={VK_NULL_HANDLE,auxiliaryView(diffuseTransmissionViews, i, frame.normal.view),
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    row.msaaSet=frame.lightingMsaaDescriptorSet;
    if (row.msaaSet) {
      row.msaaImages[0]={VK_NULL_HANDLE,auxiliaryView(anisotropyMsaaViews, i, frame.normalMsaa.view),
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      row.msaaImages[1]={VK_NULL_HANDLE,auxiliaryView(diffuseTransmissionMsaaViews, i, frame.normalMsaa.view),
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    state.frames.push_back(row);
  }
  return result;
}

bool FrameResourceManager::canPublishAuxiliaryBindings(const PreparedAuxiliaryBindings& value) const noexcept {
  if(!value) return false;
  const auto& state=*value.state_;
  if(state.owner!=this || state.identity!=descriptorBindingOwner_ || state.epoch!=descriptorBindingEpoch_ ||
      descriptorBindingEpoch_==UINT64_MAX || state.pool!=lightingPool_ || state.layout!=lightingLayout_ ||
      state.frames.size()!=frames_.size()) return false;
  for(size_t i=0;i<frames_.size();++i) {
    const auto& row = state.frames[i];
    const auto& frame = frames_[i];
    if(row.set!=frame.lightingDescriptorSet || row.msaaSet!=frame.lightingMsaaDescriptorSet ||
        (state.anisotropyFallback && row.images[0].imageView!=frame.normal.view) ||
        (state.diffuseFallback && row.images[1].imageView!=frame.normal.view) ||
        (row.msaaSet && ((state.anisotropyMsaaFallback && row.msaaImages[0].imageView!=frame.normalMsaa.view) ||
                        (state.diffuseMsaaFallback && row.msaaImages[1].imageView!=frame.normalMsaa.view)))) return false;
  }
  return true;
}

bool FrameResourceManager::publishAuxiliaryBindings(PreparedAuxiliaryBindings& value) noexcept {
  if(!canPublishAuxiliaryBindings(value)) return false;
  for (const auto& row : value.state_->frames) {
    std::array<VkWriteDescriptorSet, 4> writes{};
    uint32_t count = 0;
    const auto appendWrites = [&](VkDescriptorSet set, const auto& images) {
      if (!set) return;
      for (uint32_t i = 0; i < images.size(); ++i) {
        auto& write = writes[count++];
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.dstBinding = 23 + i;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        write.pImageInfo = &images[i];
      }
    };
    appendWrites(row.set, row.images);
    appendWrites(row.msaaSet, row.msaaImages);
    vkUpdateDescriptorSets(device_->device(), count, writes.data(), 0, nullptr);
  }
  std::fill(descriptorUpdateKeys_.begin(), descriptorUpdateKeys_.end(), std::nullopt);
  ++descriptorBindingEpoch_;
  value.state_->owner=nullptr; // Keep prepared storage for destruction outside publication.
  return true;
}

// -----------------------------------------------------------------------
FrameResourceManager::FrameResourceManager(
    std::shared_ptr<container::gpu::VulkanDevice> device,
    container::gpu::AllocationManager&            allocationManager,
    container::gpu::PipelineManager&            pipelineManager,
    container::gpu::SwapChainManager&                     swapChainManager,
    VkCommandPool                                  commandPool)
    : device_(std::move(device)),
      allocationMgr_(&allocationManager),
      pipelineMgr_(&pipelineManager),
      swapChain_(&swapChainManager),
      commandPool_(commandPool) {}

FrameResourceManager::~FrameResourceManager() {
  destroy();
  allocationMgr_->destroyBuffer(fallbackTileGridBuffer_);
  allocationMgr_->destroyBuffer(fallbackExposureStateBuffer_);
  allocationMgr_->destroyBuffer(fallbackShadowDataBuffer_);
  destroyAttachment(fallbackShadowAtlas_);
  if (fallbackShadowSampler_ != VK_NULL_HANDLE) {
    destroyOwnedSampler(device_->device(), fallbackShadowSampler_, nullptr);
    fallbackShadowSampler_ = VK_NULL_HANDLE;
  }
  allocationMgr_->destroyBuffer(fallbackLocalShadowDataBuffer_);
  destroyAttachment(fallbackLocalShadowAtlas_);
  if (fallbackLocalShadowSampler_ != VK_NULL_HANDLE) {
    destroyOwnedSampler(device_->device(), fallbackLocalShadowSampler_, nullptr);
    fallbackLocalShadowSampler_ = VK_NULL_HANDLE;
  }
  if (gBufferSampler_ != VK_NULL_HANDLE) {
    destroyOwnedSampler(device_->device(), gBufferSampler_, nullptr);
    gBufferSampler_ = VK_NULL_HANDLE;
  }
}

// -----------------------------------------------------------------------
// Descriptor set layouts
// -----------------------------------------------------------------------
void FrameResourceManager::createDescriptorSetLayouts() {
  if (lightingLayout_ == VK_NULL_HANDLE) {
    std::array<VkDescriptorSetLayoutBinding, 31> b = {{
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,  1,
         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLER,          1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {7, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {9, VK_DESCRIPTOR_TYPE_SAMPLER,           1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        // IBL bindings (10-14)
        {10, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // irradiance cubemap
        {11, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // prefiltered specular cubemap
        {12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // BRDF LUT
        {13, VK_DESCRIPTOR_TYPE_SAMPLER,          1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // env sampler
        {14, VK_DESCRIPTOR_TYPE_SAMPLER,          1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // BRDF LUT sampler
        // AO bindings (15-16)
        {15, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // AO texture
        {16, VK_DESCRIPTOR_TYPE_SAMPLER,          1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // AO sampler
        {17, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},  // specular/F0 G-buffer
        // Local light shadow bindings (18-20)
        {18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,   1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {19, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {20, VK_DESCRIPTOR_TYPE_SAMPLER,          1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {21, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // material layers
        {22, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // material sheen
        {23, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // anisotropy tangent/strength
        {24, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // diffuse transmission color/factor
        {25, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // resolved contact depth
        {26, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,    1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // resolved contact normal
    }};
    b[kOpaqueReceiverIdBinding] = {kOpaqueReceiverIdBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                   VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    b[kSceneRefractionColorBinding] = {kSceneRefractionColorBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                      VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    b[kSceneRefractionDepthBinding] = {kSceneRefractionDepthBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                      VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    b[kSceneRefractionAvailabilityBinding] = {kSceneRefractionAvailabilityBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                             VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    for (const auto binding : {0, 2, 3, 4, 10, 11, 12, 13, 14, 15, 16, 17, 21, 22, 23, 24})
      b[binding].stageFlags |= VK_SHADER_STAGE_COMPUTE_BIT;
    const std::vector<VkDescriptorBindingFlags> flags(b.size(), 0);
    lightingLayout_ = pipelineMgr_->createDescriptorSetLayout(
        {b.begin(), b.end()}, flags);
  }

  if (postProcessLayout_ == VK_NULL_HANDLE) {
    const std::array<VkDescriptorSetLayoutBinding, 18> b = {{
        {0, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr},
        {7, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr}, // bloom texture
        {8, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr}, // bloom sampler
        {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr}, // tile grid SSBO
        {10, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr}, // camera UBO
        {11, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr}, // shadow UBO
        {12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
         nullptr}, // shadow atlas
        {14, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,       1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // temporal motion
        {15, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // temporal diagnostics
        {13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // exposure state
        {16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, // linear capture
        {kBimSelectionStrokeBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    }};
    const std::vector<VkDescriptorBindingFlags> flags(b.size(), 0);
    postProcessLayout_ = pipelineMgr_->createDescriptorSetLayout(
        {b.begin(), b.end()}, flags);
  }

  if (oitLayout_ == VK_NULL_HANDLE) {
    const std::array<VkDescriptorSetLayoutBinding, 4> b = {{
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    }};
    const std::vector<VkDescriptorBindingFlags> flags(b.size(), 0);
    oitLayout_ = pipelineMgr_->createDescriptorSetLayout(
        {b.begin(), b.end()}, flags);
  }
}

// -----------------------------------------------------------------------
void FrameResourceManager::createGBufferSampler() {
  if (gBufferSampler_ != VK_NULL_HANDLE) return;

  VkSamplerCreateInfo info{};
  info.sType            = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  info.magFilter        = VK_FILTER_LINEAR;
  info.minFilter        = VK_FILTER_LINEAR;
  info.mipmapMode       = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  info.addressModeU     = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.addressModeV     = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.addressModeW     = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.minLod           = 0.0f;
  info.maxLod           = 0.0f;
  info.maxAnisotropy    = 1.0f;
  info.borderColor      = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;

  if (createOwnedSampler(device_->device(), &info, nullptr, &gBufferSampler_) != VK_SUCCESS)
    throw std::runtime_error("failed to create GBuffer sampler");
}

// -----------------------------------------------------------------------
void FrameResourceManager::validateOitFormatSupport() const {
  VkFormatProperties props{};
  vkGetPhysicalDeviceFormatProperties(device_->physicalDevice(),
                                      formats_.oitHeadPointer, &props);
  constexpr VkFormatFeatureFlags kRequiredOitFeatures =
      VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
  if ((props.optimalTilingFeatures & kRequiredOitFeatures) !=
      kRequiredOitFeatures)
    throw std::runtime_error(
        "GPU does not support R32_UINT storage/transfer images for exact OIT");
}

void FrameResourceManager::validatePickIdFormatSupport() const {
  VkFormatProperties props{};
  vkGetPhysicalDeviceFormatProperties(device_->physicalDevice(),
                                      formats_.pickId, &props);
  constexpr VkFormatFeatureFlags kRequiredPickFeatures =
      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
  if ((props.optimalTilingFeatures & kRequiredPickFeatures) !=
      kRequiredPickFeatures) {
    throw std::runtime_error(
        "GPU does not support R32_UINT color/transfer images for picking");
  }
}

// -----------------------------------------------------------------------
uint64_t FrameResourceManager::requestedOitNodeCapacity() const {
  const uint64_t pixels = static_cast<uint64_t>(sceneExtent_.width) * sceneExtent_.height;
  const uint64_t desired = std::min(pixels, std::numeric_limits<uint64_t>::max() /
                                               kOitAvgNodesPerPixel) *
                           kOitAvgNodesPerPixel;
  return std::max({uint64_t{1}, desired, oitNodeCapacityFloor_});
}

// -----------------------------------------------------------------------
bool FrameResourceManager::growOitPoolIfNeeded(uint32_t imageIndex) {
  if (imageIndex >= frames_.size()) return false;
  auto& frame = frames_[imageIndex];
  if (frame.oitCounterBuffer.buffer == VK_NULL_HANDLE) return false;

  auto* mapped = static_cast<const uint32_t*>(
      frame.oitCounterBuffer.allocation_info.pMappedData);
  if (!mapped) return false;

  if (vmaInvalidateAllocation(allocationMgr_->memoryManager()->allocator(),
                               frame.oitCounterBuffer.allocation, 0,
                               kOitCounterBufferSize) != VK_SUCCESS)
    throw std::runtime_error("failed to invalidate OIT counter buffer");

  const auto counters =
      std::span<const uint32_t, kOitCounterWordCount>(mapped, kOitCounterWordCount);
  const uint64_t required =
      requiredOitNodeCapacityAfterOverflow(counters, frame.oitNodeCapacity);
  if (required == 0) return false;

  uint64_t growthLimit = maxOitNodeCapacity_;
  if (frame.gaussianOitDraws) {
    // Gaussian coverage can submit many fragments for one pixel. Limit its
    // growth across every swapchain image while keeping the ordinary viewport pool.
    constexpr uint64_t kGaussianOitGrowthBudget = 384ull * 1024 * 1024;
    const uint64_t pixels = uint64_t{sceneExtent_.width} * sceneExtent_.height;
    const uint64_t baseline = std::min(pixels, growthLimit / kOitAvgNodesPerPixel) * kOitAvgNodesPerPixel;
    const uint64_t budgetNodes = kGaussianOitGrowthBudget / sizeof(OitNode) / frames_.size();
    growthLimit = std::min(growthLimit, std::max(baseline, budgetNodes));
  }
  if (frame.oitNodeCapacity >= growthLimit) {
    if (!oitPoolOverflowed_)
      spdlog::warn("OIT storage reached the {} limit of {} nodes. Some transparent fragments were dropped.",
                   frame.gaussianOitDraws && growthLimit < maxOitNodeCapacity_ ? "Gaussian frame budget" : "device",
                   growthLimit);
    oitPoolOverflowed_ = true;
    return false;
  }

  oitNodeCapacityFloor_ = std::max<uint64_t>(required, uint64_t{frame.oitNodeCapacity} * 2);
  if (frame.gaussianOitDraws) oitNodeCapacityFloor_ = std::min(oitNodeCapacityFloor_, growthLimit);
  ++oitPoolGrowCount_;
  return true;
}

// -----------------------------------------------------------------------
// create / destroy
// -----------------------------------------------------------------------
void FrameResourceManager::create(
    const GBufferFormats&                    formats,
    RenderingPassHandle                             depthPrepassPass,
    RenderingPassHandle                             bimDepthPrepassPass,
    RenderingPassHandle                             gBufferPass,
    RenderingPassHandle                             bimGBufferPass,
    RenderingPassHandle                             transparentPickPass,
    RenderingPassHandle                             lightingPass,
    RenderingPassHandle                             deferredLightingMsaaPass,
    RenderingPassHandle                             forwardLightingPass,
    RenderingPassHandle                             forwardTransparentPass,
    RenderingPassHandle                             transformGizmoPass,
    VkSampleCountFlagBits                    msaaSampleCount,
    std::span<const container::gpu::AllocatedBuffer> cameraBuffers,
    const container::gpu::AllocatedBuffer& objectBuffer,
    VkExtent2D sceneExtent) {
  const bool wasRangeLimited = oitStorageRangeLimited();
  const VkExtent2D previousExtent = sceneExtent_;
  destroy();
  const VkExtent2D displayExtent = swapChain_->extent();
  sceneExtent_ = sceneExtent.width && sceneExtent.height ? sceneExtent : displayExtent;
  if (sceneExtent_.width > displayExtent.width || sceneExtent_.height > displayExtent.height)
    throw std::invalid_argument("scene extent cannot exceed the presentation extent");

  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(device_->physicalDevice(), &properties);
  // This Vulkan limit is a 32-bit byte count. It also keeps every Slang
  // structured-buffer byte offset and the counter's overflow value in range.
  maxOitNodeCapacity_ = properties.limits.maxStorageBufferRange / sizeof(OitNode);
  if (maxOitNodeCapacity_ == 0)
    throw std::runtime_error("storage buffer range cannot fit an OIT node");
  if (properties.limits.maxStorageBufferRange < kOitCounterBufferSize)
    throw std::runtime_error("storage buffer range cannot fit the OIT allocation counters");
  oitPoolOverflowed_ = false;
  const auto requestedCapacity = requestedOitNodeCapacity();
  const auto nodeCapacity = static_cast<uint32_t>(
      std::min<uint64_t>(requestedCapacity, maxOitNodeCapacity_));
  oitPoolCapacityClamped_ = requestedCapacity > maxOitNodeCapacity_;
  if (oitPoolCapacityClamped_ &&
      (!wasRangeLimited || previousExtent.width != sceneExtent_.width ||
       previousExtent.height != sceneExtent_.height))
    spdlog::warn("OIT node pool limited to {} of {} requested nodes per image "
                 "by the storage buffer range limit", nodeCapacity, requestedCapacity);

  formats_         = formats;
  depthPrepassPass_ = depthPrepassPass;
  bimDepthPrepassPass_ = bimDepthPrepassPass;
  gBufferPass_      = gBufferPass;
  bimGBufferPass_   = bimGBufferPass;
  transparentPickPass_ = transparentPickPass;
  lightingPass_     = lightingPass;
  forwardLightingPass_ = forwardLightingPass;
  forwardTransparentPass_ = forwardTransparentPass;
  transformGizmoPass_ = transformGizmoPass;
  sampleCount_ = msaaSampleCount;
  sceneColorMsaaUsage_ = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  if (device_->enabledFeatures().sampleRateShading &&
      supportsSampledMsaaSceneColor(device_->physicalDevice(), formats_.sceneColor,
                                    sampleCount_, sceneExtent_)) {
    sceneColorMsaaUsage_ |= VK_IMAGE_USAGE_SAMPLED_BIT;
  }
  deferredLightingMsaaPass_ =
      deferredLightingMsaaPass != VK_NULL_HANDLE &&
              supportsDeferredMsaaLighting(device_->physicalDevice(), formats_,
                                           sampleCount_, sceneExtent_) &&
              supportsSampledMsaaSceneColor(device_->physicalDevice(), formats_.pickId,
                                            sampleCount_, sceneExtent_)
          ? deferredLightingMsaaPass
          : VK_NULL_HANDLE;
  pickIdMsaaUsage_ = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  if (deferredLightingMsaaPass_ != VK_NULL_HANDLE &&
      supportsSampledMsaaSceneColor(device_->physicalDevice(), formats_.pickId, sampleCount_, sceneExtent_))
    pickIdMsaaUsage_ |= VK_IMAGE_USAGE_SAMPLED_BIT;

  validateOitFormatSupport();
  validatePickIdFormatSupport();
  ensureFallbackTileGridBuffer();
  ensureFallbackExposureStateBuffer();

  const uint32_t n = static_cast<uint32_t>(swapChain_->imageCount());
  if (n == 0) return;

  VkDevice dev = device_->device();

  // --- Descriptor pools ---
  {
    const uint32_t lightingSetCapacity = sampleCount_ != VK_SAMPLE_COUNT_1_BIT &&
        device_->enabledFeatures().sampleRateShading ? 2 * n : n;
    std::array<VkDescriptorPoolSize, 3> sizes = {{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, lightingSetCapacity * 4},
        {VK_DESCRIPTOR_TYPE_SAMPLER, lightingSetCapacity * 6},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, lightingSetCapacity * 21},
    }};
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.maxSets       = lightingSetCapacity;
    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    ci.pPoolSizes    = sizes.data();
    if (createOwnedDescriptorPool(dev, &ci, nullptr, &lightingPool_) != VK_SUCCESS)
      throw std::runtime_error("failed to create lighting descriptor pool");
  }
  {
    std::array<VkDescriptorPoolSize, 4> sizes = {{
        {VK_DESCRIPTOR_TYPE_SAMPLER, n * 2},          // gBuffer sampler + bloom sampler
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, n * 11},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, n * 3},   // tile grid, exposure state, linear capture
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, n * 2},   // camera + shadow UBO
    }};
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.maxSets       = n;
    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    ci.pPoolSizes    = sizes.data();
    if (createOwnedDescriptorPool(dev, &ci, nullptr, &postProcessPool_) != VK_SUCCESS)
      throw std::runtime_error("failed to create post-process descriptor pool");
  }
  {
    std::array<VkDescriptorPoolSize, 3> sizes = {{
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  n},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, n * 2},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, n},
    }};
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.maxSets       = n;
    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    ci.pPoolSizes    = sizes.data();
    if (createOwnedDescriptorPool(dev, &ci, nullptr, &oitPool_) != VK_SUCCESS)
      throw std::runtime_error("failed to create OIT descriptor pool");
  }

  // --- Allocate descriptor sets ---
  auto allocSets = [&](VkDescriptorPool pool, VkDescriptorSetLayout layout,
                       uint32_t count) {
    std::vector<VkDescriptorSetLayout> layouts(count, layout);
    std::vector<VkDescriptorSet>       sets(count, VK_NULL_HANDLE);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool     = pool;
    ai.descriptorSetCount = count;
    ai.pSetLayouts        = layouts.data();
    if (vkAllocateDescriptorSets(dev, &ai, sets.data()) != VK_SUCCESS)
      throw std::runtime_error("failed to allocate descriptor sets");
    return sets;
  };

  auto lightSets = allocSets(lightingPool_,    lightingLayout_,    n);
  auto postSets  = allocSets(postProcessPool_, postProcessLayout_, n);
  auto oitSets   = allocSets(oitPool_,         oitLayout_,         n);

  // --- Per-frame attachments, buffers, framebuffers ---
  frames_.resize(n);
  descriptorUpdateKeys_.resize(n);
  const VkExtent2D ext = sceneExtent_;
  const bool useMsaa = sampleCount_ != VK_SAMPLE_COUNT_1_BIT;
  const bool retainDepthSamples = (sceneColorMsaaUsage_ & VK_IMAGE_USAGE_SAMPLED_BIT) != 0 &&
      supportsSampledMsaaDepthStencil(device_->physicalDevice(), formats_.depthStencil,
                                     sampleCount_, sceneExtent_);
  if (useMsaa && (sceneColorMsaaUsage_ & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
    sceneRefractionDepthFallback_ = createAttachment(formats_.sceneColor,
        VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_, VkExtent2D{1, 1});
  }

  for (uint32_t i = 0; i < n; ++i) {
    auto& f = frames_[i];
    f.lightingDescriptorSet    = lightSets[i];
    f.postProcessDescriptorSet = postSets[i];
    f.oitDescriptorSet         = oitSets[i];
    f.bimSelectionStroke = createAttachment(kBimSelectionStrokeFormat,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_COLOR_BIT, VK_SAMPLE_COUNT_1_BIT, displayExtent);
    const VkDescriptorImageInfo selectionImage{VK_NULL_HANDLE, f.bimSelectionStroke.view,
                                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet selectionWrite{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = f.postProcessDescriptorSet, .dstBinding = kBimSelectionStrokeBinding,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &selectionImage};
    vkUpdateDescriptorSets(dev, 1, &selectionWrite, 0, nullptr);

    f.albedo   = createAttachment(formats_.albedo,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.sceneRefractionAvailability = allocationMgr_->createBuffer(16,
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
    bindSceneRefraction(dev, f, sceneRefractionDepthFallback_.view);
    f.normal   = createAttachment(formats_.normal,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.material = createAttachment(formats_.material,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.emissive = createAttachment(formats_.emissive,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.specular = createAttachment(formats_.specular,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.pickId = createAttachment(formats_.pickId,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.materialLayers = createAttachment(formats_.materialLayers,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    f.opaqueReceiverIds = createAttachment(formats_.pickId, kOpaqueReceiverIdUsage, VK_IMAGE_ASPECT_COLOR_BIT);
    bindOpaqueReceiverIdView(dev, f.lightingDescriptorSet, f.opaqueReceiverIds.view);
    f.materialSheen = createAttachment(formats_.materialSheen,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    if (useMsaa) {
      const VkImageUsageFlags gbufferMsaaUsage =
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
          (deferredLightingMsaaPass_ != VK_NULL_HANDLE ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
      f.albedoMsaa = createAttachment(formats_.albedo,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.normalMsaa = createAttachment(formats_.normal,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.materialMsaa = createAttachment(formats_.material,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.emissiveMsaa = createAttachment(formats_.emissive,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.specularMsaa = createAttachment(formats_.specular,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.pickIdMsaa = createAttachment(formats_.pickId,
                   pickIdMsaaUsage_,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.materialLayersMsaa = createAttachment(formats_.materialLayers,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
      f.materialSheenMsaa = createAttachment(formats_.materialSheen,
                   gbufferMsaaUsage,
                   VK_IMAGE_ASPECT_COLOR_BIT, sampleCount_);
    }
    f.sceneColor = createAttachment(formats_.sceneColor,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_STORAGE_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);
    if (useMsaa) {
      f.sceneColorMsaa = createAttachment(formats_.sceneColor,
          sceneColorMsaaUsage_, VK_IMAGE_ASPECT_COLOR_BIT,
          sampleCount_);
    }
    f.oitHeadPointers = createAttachment(formats_.oitHeadPointer,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT);

    f.oitNodeCapacity = nodeCapacity;
    f.linearCaptureFallback = allocationMgr_->createBuffer(
        sizeof(glm::vec4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO);
    f.oitNodeBuffer = allocationMgr_->createBuffer(
        sizeof(OitNode) * f.oitNodeCapacity,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
    f.oitCounterBuffer = allocationMgr_->createBuffer(
        kOitCounterBufferSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VMA_MEMORY_USAGE_AUTO,
        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
            VMA_ALLOCATION_CREATE_MAPPED_BIT);
    // Pool growth reads the counters before recording the frame's GPU clear.
    // A newly created frame (also after MSAA/resize) has no prior submission,
    // so initialize its mapped occupancy rather than interpreting reused
    // allocation contents as an overflow and growing the pool to that value.
    auto *initialCounter = static_cast<uint32_t *>(
        f.oitCounterBuffer.allocation_info.pMappedData);
    if (!initialCounter)
      throw std::runtime_error("OIT counter buffer is not persistently mapped");
    std::fill_n(initialCounter, kOitCounterWordCount, 0u);
    if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(),
                           f.oitCounterBuffer.allocation, 0,
                           kOitCounterBufferSize) != VK_SUCCESS)
      throw std::runtime_error("failed to initialize OIT counter buffer");
    f.oitMetadataBuffer = allocationMgr_->createBuffer(
        sizeof(OitMetadata),
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        VMA_MEMORY_USAGE_AUTO,
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
            VMA_ALLOCATION_CREATE_MAPPED_BIT);
    f.depthStencil = createAttachment(formats_.depthStencil,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (useMsaa) {
      const VkImageUsageFlags depthMsaaUsage =
          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
          (retainDepthSamples ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
      f.depthStencilMsaa = createAttachment(
          formats_.depthStencil, depthMsaaUsage,
          VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
          sampleCount_);
    }
    f.pickDepth = createAttachment(formats_.depthStencil,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);

    // Create a depth-only image view for shader sampling.
    {
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image    = f.depthStencil.image;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format   = formats_.depthStencil;
      vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
      if (createVulkanImageView(dev, &vi, nullptr, &f.depthSamplingView) != VK_SUCCESS)
        throw std::runtime_error("failed to create depth sampling view");
      if (retainDepthSamples) {
        vi.image = f.depthStencilMsaa.image;
        if (createVulkanImageView(dev, &vi, nullptr, &f.depthSamplingViewMsaa) != VK_SUCCESS)
          throw std::runtime_error("failed to create multisample depth sampling view");
      }
    }

    writeOitMetadata(f);

    // Depth prepass framebuffer
    {
      std::array<VkImageView, 2> views = {f.depthStencilMsaa.view,
                                          f.depthStencil.view};
      const VkImageView singleSampleDepthView = f.depthStencil.view;
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass      = depthPrepassPass_;
      fbi.attachmentCount = useMsaa ? static_cast<uint32_t>(views.size()) : 1u;
      fbi.pAttachments    = useMsaa ? views.data() : &singleSampleDepthView;
      fbi.width           = ext.width;
      fbi.height          = ext.height;
      fbi.layers          = 1;
      if (createRenderingTarget(dev, &fbi, nullptr, &f.depthPrepassFramebuffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create depth prepass framebuffer");
    }

    // BIM depth prepass framebuffer
    {
      std::array<VkImageView, 2> views = {f.depthStencilMsaa.view,
                                          f.depthStencil.view};
      const VkImageView singleSampleDepthView = f.depthStencil.view;
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass      = bimDepthPrepassPass_;
      fbi.attachmentCount = useMsaa ? static_cast<uint32_t>(views.size()) : 1u;
      fbi.pAttachments    = useMsaa ? views.data() : &singleSampleDepthView;
      fbi.width           = ext.width;
      fbi.height          = ext.height;
      fbi.layers          = 1;
      if (createRenderingTarget(dev, &fbi, nullptr,
                              &f.bimDepthPrepassFramebuffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create BIM depth prepass framebuffer");
    }

    // GBuffer framebuffer
    {
      std::array<VkImageView, 9> views = {
          f.albedo.view, f.normal.view,   f.material.view, f.emissive.view,
          f.specular.view, f.pickId.view, f.materialLayers.view,
          f.materialSheen.view, f.depthStencil.view};
      std::array<VkImageView, 18> msaaViews = {
          f.albedoMsaa.view,   f.normalMsaa.view,   f.materialMsaa.view,
          f.emissiveMsaa.view, f.specularMsaa.view, f.pickIdMsaa.view,
          f.materialLayersMsaa.view, f.materialSheenMsaa.view,
          f.depthStencilMsaa.view,
          f.albedo.view,       f.normal.view,       f.material.view,
          f.emissive.view,     f.specular.view,     f.materialLayers.view,
          f.materialSheen.view, f.depthStencil.view, f.pickId.view};
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass      = gBufferPass_;
      fbi.attachmentCount = useMsaa ? static_cast<uint32_t>(msaaViews.size())
                                    : static_cast<uint32_t>(views.size());
      fbi.pAttachments    = useMsaa ? msaaViews.data() : views.data();
      fbi.width           = ext.width;
      fbi.height          = ext.height;
      fbi.layers          = 1;
      if (createRenderingTarget(dev, &fbi, nullptr, &f.gBufferFramebuffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create GBuffer framebuffer");
    }

    // BIM GBuffer framebuffer
    {
      std::array<VkImageView, 9> views = {
          f.albedo.view, f.normal.view,   f.material.view, f.emissive.view,
          f.specular.view, f.pickId.view, f.materialLayers.view,
          f.materialSheen.view, f.depthStencil.view};
      std::array<VkImageView, 18> msaaViews = {
          f.albedoMsaa.view,   f.normalMsaa.view,   f.materialMsaa.view,
          f.emissiveMsaa.view, f.specularMsaa.view, f.pickIdMsaa.view,
          f.materialLayersMsaa.view, f.materialSheenMsaa.view,
          f.depthStencilMsaa.view,
          f.albedo.view,       f.normal.view,       f.material.view,
          f.emissive.view,     f.specular.view,     f.materialLayers.view,
          f.materialSheen.view, f.depthStencil.view, f.pickId.view};
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass      = bimGBufferPass_;
      fbi.attachmentCount = useMsaa ? static_cast<uint32_t>(msaaViews.size())
                                    : static_cast<uint32_t>(views.size());
      fbi.pAttachments    = useMsaa ? msaaViews.data() : views.data();
      fbi.width           = ext.width;
      fbi.height          = ext.height;
      fbi.layers          = 1;
      if (createRenderingTarget(dev, &fbi, nullptr,
                              &f.bimGBufferFramebuffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create BIM GBuffer framebuffer");
    }

    // Transparent pick framebuffer
    {
      std::array<VkImageView, 2> views = {f.pickId.view, f.pickDepth.view};
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass = transparentPickPass_;
      fbi.attachmentCount = static_cast<uint32_t>(views.size());
      fbi.pAttachments = views.data();
      fbi.width = ext.width;
      fbi.height = ext.height;
      fbi.layers = 1;
      if (createRenderingTarget(dev, &fbi, nullptr,
                              &f.transparentPickFramebuffer) != VK_SUCCESS) {
        throw std::runtime_error(
            "failed to create transparent pick framebuffer");
      }
    }

    // Lighting framebuffer
    {
      std::array<VkImageView, 2> views = {f.sceneColor.view, f.depthStencil.view};
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass      = lightingPass_;
      fbi.attachmentCount = static_cast<uint32_t>(views.size());
      fbi.pAttachments    = views.data();
      fbi.width           = ext.width;
      fbi.height          = ext.height;
      fbi.layers          = 1;
      if (createRenderingTarget(dev, &fbi, nullptr, &f.lightingFramebuffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create lighting framebuffer");
    }

    if (deferredLightingMsaaPass_ != VK_NULL_HANDLE) {
      const std::array views{f.sceneColorMsaa.view, f.depthStencilMsaa.view,
                             f.sceneColor.view};
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass = deferredLightingMsaaPass_;
      fbi.attachmentCount = static_cast<uint32_t>(views.size());
      fbi.pAttachments = views.data();
      fbi.width = ext.width;
      fbi.height = ext.height;
      fbi.layers = 1;
      if (createRenderingTarget(dev, &fbi, nullptr, &f.deferredLightingMsaaFramebuffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create deferred MSAA lighting framebuffer");
    }

    // Forward opaque and transparency targets
    {
      const std::array views{
          useMsaa ? f.sceneColorMsaa.view : f.sceneColor.view,
          useMsaa ? f.depthStencilMsaa.view : f.depthStencil.view,
          f.sceneColor.view};
      RenderingTargetCreateInfo fbi{};
      fbi.renderPass = forwardLightingPass_;
      fbi.attachmentCount = useMsaa ? 3u : 2u;
      fbi.pAttachments = views.data();
      fbi.width = ext.width;
      fbi.height = ext.height;
      if (createRenderingTarget(dev, &fbi, nullptr,
                                &f.forwardLightingFramebuffer) != VK_SUCCESS) {
        throw std::runtime_error("failed to create forward lighting target");
      }
      const std::array transparentViews{f.sceneColor.view, f.depthStencil.view};
      fbi.renderPass = forwardTransparentPass_;
      fbi.attachmentCount = 2u;
      fbi.pAttachments = transparentViews.data();
      if (createRenderingTarget(dev, &fbi, nullptr,
                                &f.forwardTransparentFramebuffer) != VK_SUCCESS) {
        throw std::runtime_error("failed to create forward transparency target");
      }
    }

    // Transform gizmo framebuffer
    {
      RenderingTargetCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fbi.renderPass = transformGizmoPass_;
      fbi.attachmentCount = 1;
      fbi.pAttachments = &f.sceneColor.view;
      fbi.width = ext.width;
      fbi.height = ext.height;
      fbi.layers = 1;
      if (createRenderingTarget(dev, &fbi, nullptr,
                              &f.transformGizmoFramebuffer) != VK_SUCCESS) {
        throw std::runtime_error(
            "failed to create transform gizmo framebuffer");
      }
    }
  }

  const bool newFallbackShadow = fallbackShadowAtlas_.image == VK_NULL_HANDLE ||
                                 fallbackShadowAtlas_.format != formats_.depthStencil;
  const bool newFallbackLocalShadow =
      fallbackLocalShadowAtlas_.image == VK_NULL_HANDLE ||
      fallbackLocalShadowAtlas_.format != formats_.depthStencil;
  try {
    if (deferredLightingMsaaPass_ && frames_.front().depthSamplingViewMsaa != VK_NULL_HANDLE) {
      const auto lightingMsaaSets = allocSets(lightingPool_, lightingLayout_, n);
      for (uint32_t i = 0; i < n; ++i) {
        frames_[i].lightingMsaaDescriptorSet = lightingMsaaSets[i];
        bindOpaqueReceiverIdView(dev, lightingMsaaSets[i], frames_[i].pickIdMsaa.view);
      }
    }
    ensureFallbackShadowResources();
    ensureFallbackLocalShadowResources();
    initializeFrameImages(
        newFallbackShadow ? fallbackShadowAtlas_.image : VK_NULL_HANDLE,
        newFallbackLocalShadow ? fallbackLocalShadowAtlas_.image : VK_NULL_HANDLE);
    updateDescriptorSets(cameraBuffers, objectBuffer);
    publishFrameResourceBindings();
  } catch (...) {
    // A resource recreation may retry with a different extent. Discard
    // fallback images whose initial layout may never have been established.
    if (newFallbackShadow)
      destroyAttachment(fallbackShadowAtlas_);
    if (newFallbackLocalShadow)
      destroyAttachment(fallbackLocalShadowAtlas_);
    destroy();
    throw;
  }
}

// -----------------------------------------------------------------------
void FrameResourceManager::destroy() {
  if(descriptorBindingEpoch_!=UINT64_MAX) ++descriptorBindingEpoch_;
  VkDevice dev = device_->device();

  for (auto& f : frames_) {
    auto destroyFB = [&](RenderingTargetHandle& fb) {
      if (fb != VK_NULL_HANDLE) { destroyRenderingTarget(dev, fb, nullptr); fb = VK_NULL_HANDLE; }
    };
    destroyFB(f.depthPrepassFramebuffer);
    destroyFB(f.bimDepthPrepassFramebuffer);
    destroyFB(f.gBufferFramebuffer);
    destroyFB(f.bimGBufferFramebuffer);
    destroyFB(f.transparentPickFramebuffer);
    destroyFB(f.lightingFramebuffer);
    destroyFB(f.deferredLightingMsaaFramebuffer);
    destroyFB(f.forwardLightingFramebuffer);
    destroyFB(f.forwardTransparentFramebuffer);
    destroyFB(f.transformGizmoFramebuffer);

    destroyAttachment(f.albedo);
    destroyAttachment(f.albedoMsaa);
    destroyAttachment(f.normal);
    destroyAttachment(f.normalMsaa);
    destroyAttachment(f.material);
    destroyAttachment(f.materialMsaa);
    destroyAttachment(f.emissive);
    destroyAttachment(f.emissiveMsaa);
    destroyAttachment(f.specular);
    destroyAttachment(f.specularMsaa);
    destroyAttachment(f.pickId);
    destroyAttachment(f.pickIdMsaa);
    destroyAttachment(f.opaqueReceiverIds);
    destroyAttachment(f.materialLayers);
    destroyAttachment(f.materialLayersMsaa);
    destroyAttachment(f.materialSheen);
    destroyAttachment(f.materialSheenMsaa);
    destroyAttachment(f.pickDepth);
    if (f.depthSamplingView != VK_NULL_HANDLE) {
      destroyVulkanImageView(dev, f.depthSamplingView, nullptr);
      f.depthSamplingView = VK_NULL_HANDLE;
    }
    if (f.depthSamplingViewMsaa != VK_NULL_HANDLE) {
      destroyVulkanImageView(dev, f.depthSamplingViewMsaa, nullptr);
      f.depthSamplingViewMsaa = VK_NULL_HANDLE;
    }
    destroyAttachment(f.depthStencil);
    destroyAttachment(f.depthStencilMsaa);
    destroyAttachment(f.temporalMotion);
    destroyAttachment(f.temporalIdentity);
    destroyAttachment(f.temporalReactive);
    destroyAttachment(f.temporalComposite);
    destroyAttachment(f.temporalDiagnostics);
    destroyAttachment(f.sceneColor);
    destroyAttachment(f.sceneColorMsaa);
    destroyAttachment(f.sceneRefractionColor);
    destroyAttachment(f.bimSelectionStroke);
    destroyAttachment(f.oitHeadPointers);

    allocationMgr_->destroyBuffer(f.oitNodeBuffer);
    allocationMgr_->destroyBuffer(f.sceneRefractionAvailability);
    allocationMgr_->destroyBuffer(f.linearCaptureFallback);
    allocationMgr_->destroyBuffer(f.oitCounterBuffer);
    allocationMgr_->destroyBuffer(f.oitMetadataBuffer);
    allocationMgr_->destroyBuffer(f.lightReceiverLinks);

    f.lightingDescriptorSet    = VK_NULL_HANDLE;
    f.postProcessDescriptorSet = VK_NULL_HANDLE;
    f.oitDescriptorSet         = VK_NULL_HANDLE;
    f.oitNodeCapacity          = 0;
  }
  frames_.clear();
  destroyAttachment(sceneRefractionDepthFallback_);
  resourceRegistry_.clearBindings();
  descriptorUpdateKeys_.clear();

  auto destroyPool = [&](VkDescriptorPool& p) {
    if (p != VK_NULL_HANDLE) { destroyOwnedDescriptorPool(dev, p, nullptr); p = VK_NULL_HANDLE; }
  };
  destroyPool(lightingPool_);
  destroyPool(postProcessPool_);
  destroyPool(oitPool_);
}

VkImage FrameResourceManager::prepareSceneRefraction(uint32_t imageIndex, bool requested,
                                                      bool multisampled) {
  auto& frame = frames_.at(imageIndex);
  requested = requested && !frame.sceneRefractionAllocationFailed &&
      (!multisampled || frame.depthSamplingViewMsaa != VK_NULL_HANDLE);
  if (requested && frame.sceneRefractionColor.image == VK_NULL_HANDLE) {
    try {
      frame.sceneRefractionColor = createAttachment(formats_.sceneColor,
          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    } catch (const std::exception& error) {
      container::log::ContainerLogger::instance().renderer()->warn(
          "Scene refraction snapshot unavailable: {}", error.what());
      frame.sceneRefractionAllocationFailed = true;
      requested = false;
    }
  }
  const bool useNativeDepth = requested && multisampled;
  if (frame.sceneRefractionSnapshotBound != requested || frame.sceneRefractionDepthBound != useNativeDepth) {
    frame.sceneRefractionSnapshotBound = requested;
    frame.sceneRefractionDepthBound = useNativeDepth;
    bindSceneRefraction(device_->device(), frame, sceneRefractionDepthFallback_.view);
  }
  return requested ? frame.sceneRefractionColor.image : VK_NULL_HANDLE;
}

void FrameResourceManager::ensureTemporalAttachments() {
  if (sampleCount_ != VK_SAMPLE_COUNT_1_BIT)
    throw std::runtime_error("TAA requires single-sample rendering");
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(device_->physicalDevice(), &properties);
  if (properties.limits.maxColorAttachments < 3)
    throw std::runtime_error(
        "TAA velocity pass requires three color attachments");
  const auto check = [&](VkFormat format, VkFormatFeatureFlags required) {
    VkFormatProperties features{};
    vkGetPhysicalDeviceFormatProperties(device_->physicalDevice(), format,
                                        &features);
    if ((features.optimalTilingFeatures & required) != required)
      throw std::runtime_error(
          "GPU lacks required TAA attachment format support; disable TAA");
  };
  constexpr auto rasterFeatures = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
  check(VK_FORMAT_R32G32B32A32_SFLOAT, rasterFeatures);
  check(VK_FORMAT_R32_UINT, rasterFeatures);
  check(VK_FORMAT_R8_UNORM, rasterFeatures);
  check(VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
  constexpr auto rasterUsage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  constexpr auto storageUsage =
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  try {
    for (auto &frame : frames_) {
      if (frame.temporalMotion.image)
        continue;
      frame.temporalMotion =
          createAttachment(VK_FORMAT_R32G32B32A32_SFLOAT, rasterUsage,
                           VK_IMAGE_ASPECT_COLOR_BIT);
      frame.temporalIdentity = createAttachment(VK_FORMAT_R32_UINT, rasterUsage,
                                                VK_IMAGE_ASPECT_COLOR_BIT);
      frame.temporalReactive = createAttachment(VK_FORMAT_R8_UNORM, rasterUsage,
                                                VK_IMAGE_ASPECT_COLOR_BIT);
      frame.temporalComposite =
          createAttachment(VK_FORMAT_R16G16B16A16_SFLOAT, storageUsage,
                           VK_IMAGE_ASPECT_COLOR_BIT);
      frame.temporalDiagnostics =
          createAttachment(VK_FORMAT_R16G16B16A16_SFLOAT, storageUsage,
                           VK_IMAGE_ASPECT_COLOR_BIT);
    }
  } catch (...) {
    for (auto &frame : frames_) {
      destroyAttachment(frame.temporalMotion);
      destroyAttachment(frame.temporalIdentity);
      destroyAttachment(frame.temporalReactive);
      destroyAttachment(frame.temporalComposite);
      destroyAttachment(frame.temporalDiagnostics);
    }
    throw;
  }
}

const FrameResources* FrameResourceManager::frame(uint32_t imageIndex) const {
  return imageIndex < frames_.size() ? &frames_[imageIndex] : nullptr;
}

FrameResources* FrameResourceManager::frame(uint32_t imageIndex) {
  return imageIndex < frames_.size() ? &frames_[imageIndex] : nullptr;
}

VkDeviceAddress FrameResourceManager::publishLightReceiverLinks(
    uint32_t imageIndex, uint64_t generation, std::span<const uint32_t> words) {
  auto* slot = frame(imageIndex);
  if (!slot || words.empty()) return 0;
  if (slot->lightReceiverLinksGeneration == generation && slot->lightReceiverLinksAddress)
    return slot->lightReceiverLinksAddress;

  const VkDeviceSize bytes = words.size_bytes();
  auto* target = &slot->lightReceiverLinks;
  container::gpu::AllocatedBuffer replacement{};
  if (bytes > slot->lightReceiverLinksCapacity) {
    const auto families = device_->asyncComputeSharingFamilies();
    replacement = allocationMgr_->createBuffer(bytes,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        families.empty() ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT, families);
    target = &replacement;
  }
  try {
    if (!target->allocation_info.pMappedData)
      throw std::runtime_error("The light receiver table has no mapped buffer");
    const VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, target->buffer};
    const auto address = vkGetBufferDeviceAddress(device_->device(), &info);
    if (!address)
      throw std::runtime_error("The light receiver table has no device address");
    std::memcpy(target->allocation_info.pMappedData, words.data(), words.size_bytes());
    if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(), target->allocation, 0, bytes) != VK_SUCCESS)
      throw std::runtime_error("Could not publish the light receiver table");
    if (replacement.buffer) {
      allocationMgr_->destroyBuffer(slot->lightReceiverLinks);
      slot->lightReceiverLinks = replacement;
      slot->lightReceiverLinksCapacity = bytes;
    }
    slot->lightReceiverLinksAddress = address;
    slot->lightReceiverLinksGeneration = generation;
    return address;
  } catch (...) {
    allocationMgr_->destroyBuffer(replacement);
    throw;
  }
}

void copyOpaqueRasterIds(VkCommandBuffer command, VkImage pickIds, VkImage snapshot,
                         VkExtent2D extent, VkPipelineStageFlags2 readStage) {
  constexpr auto sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr auto source = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  constexpr auto destination = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  constexpr auto copy = VK_PIPELINE_STAGE_2_COPY_BIT;
  const auto barrier = [](VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                          VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                          VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    return VkImageMemoryBarrier2{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = srcStage, .srcAccessMask = srcAccess,
        .dstStageMask = dstStage, .dstAccessMask = dstAccess,
        .oldLayout = oldLayout, .newLayout = newLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  };
  const auto transition = [command](const std::array<VkImageMemoryBarrier2, 2>& barriers) {
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 2, .pImageMemoryBarriers = barriers.data()};
    vkCmdPipelineBarrier2(command, &dependency);
  };
  transition({barrier(pickIds, sampled, source, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                      copy, VK_ACCESS_2_TRANSFER_READ_BIT),
              barrier(snapshot, VK_IMAGE_LAYOUT_UNDEFINED, destination, VK_PIPELINE_STAGE_2_NONE,
                      0, copy, VK_ACCESS_2_TRANSFER_WRITE_BIT)});
  constexpr VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  const VkImageCopy region{layer, {}, layer, {}, {extent.width, extent.height, 1}};
  vkCmdCopyImage(command, pickIds, source, snapshot, destination, 1, &region);
  transition({barrier(pickIds, source, sampled, copy, VK_ACCESS_2_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT),
              barrier(snapshot, destination, sampled, copy, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      readStage, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
}

// -----------------------------------------------------------------------
void FrameResourceManager::setPostProcessColorSource(uint32_t imageIndex,VkImageView view,VkImageLayout layout) {
  VkDescriptorImageInfo info{VK_NULL_HANDLE,view,layout};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet=frames_.at(imageIndex).postProcessDescriptorSet;write.dstBinding=1;
  write.descriptorCount=1;write.descriptorType=VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;write.pImageInfo=&info;
  vkUpdateDescriptorSets(device_->device(),1,&write,0,nullptr);
}
void FrameResourceManager::setLinearCaptureTarget(uint32_t imageIndex, VkBuffer buffer) {
  const auto& resources = frames_.at(imageIndex);
  const VkDescriptorBufferInfo target = buffer
      ? VkDescriptorBufferInfo{buffer, 0, VK_WHOLE_SIZE}
      : VkDescriptorBufferInfo{resources.linearCaptureFallback.buffer, 0, sizeof(glm::vec4)};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = resources.postProcessDescriptorSet;
  write.dstBinding = 16;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &target;
  vkUpdateDescriptorSets(device_->device(), 1, &write, 0, nullptr);
}

void FrameResourceManager::updateDescriptorSets(
    std::span<const container::gpu::AllocatedBuffer> cameraBuffers,
    const container::gpu::AllocatedBuffer& objectBuffer,
    VkImageView shadowAtlasView,
    VkSampler   shadowSampler,
    std::span<const container::gpu::AllocatedBuffer> shadowUbos,
    VkImageView localShadowAtlasView,
    VkSampler   localShadowSampler,
    std::span<const container::gpu::AllocatedBuffer> localShadowUbos,
    VkImageView irradianceView,
    VkImageView prefilteredView,
    VkImageView brdfLutView,
    VkSampler   envSampler,
    VkSampler   brdfLutSampler,
    std::span<const VkImageView> aoTextureViews,
    VkSampler   aoSampler,
    std::span<const VkImageView> bloomTextureViews,
    VkSampler   bloomSampler,
    std::span<const container::gpu::AllocatedBuffer> tileGridBuffers,
    VkDeviceSize tileGridBufferSize,
    std::span<const container::gpu::AllocatedBuffer> exposureStateBuffers,
    VkDeviceSize exposureStateBufferSize,
    std::span<const VkImageView> anisotropyViews,
    std::span<const VkImageView> diffuseTransmissionViews,
    std::optional<uint32_t> retiredImage,
    std::span<const VkImageView> anisotropyMsaaViews,
    std::span<const VkImageView> diffuseTransmissionMsaaViews) {
  (void)objectBuffer;  // reserved for future per-frame object buffer binding
  if (cameraBuffers.empty()) return;

  DescriptorUpdateKey nextKey{};
  nextKey.shadowAtlasView   = shadowAtlasView;
  nextKey.shadowSampler     = shadowSampler;
  nextKey.localShadowAtlasView = localShadowAtlasView;
  nextKey.localShadowSampler = localShadowSampler;
  nextKey.irradianceView    = irradianceView;
  nextKey.prefilteredView   = prefilteredView;
  nextKey.brdfLutView       = brdfLutView;
  nextKey.envSampler        = envSampler;
  nextKey.brdfLutSampler    = brdfLutSampler;
  nextKey.aoSampler         = aoSampler;
  nextKey.bloomSampler      = bloomSampler;
  nextKey.tileGridBufferSize = tileGridBufferSize;
  nextKey.exposureStateBufferSize = exposureStateBufferSize;

  VkDevice dev = device_->device();
  const size_t begin = retiredImage.value_or(0);
  const size_t end = retiredImage ? std::min(begin + 1, frames_.size()) : frames_.size();
  for (size_t frameIndex = begin; frameIndex < end; ++frameIndex) {
    auto& previousKey = descriptorUpdateKeys_[frameIndex];
    auto& f = frames_[frameIndex];
    const auto& cameraBuffer =
        cameraBuffers[std::min(frameIndex, cameraBuffers.size() - 1)];
    if (cameraBuffer.buffer == VK_NULL_HANDLE) continue;
    const auto bufferAt = [frameIndex](std::span<const container::gpu::AllocatedBuffer> buffers) {
      return buffers.empty() ? VK_NULL_HANDLE : buffers[std::min(frameIndex, buffers.size() - 1)].buffer;
    };
    const auto viewAt = [frameIndex](std::span<const VkImageView> views, VkImageView fallback = VK_NULL_HANDLE) {
      return frameIndex < views.size() ? views[frameIndex] : fallback;
    };
    nextKey.cameraBuffer = cameraBuffer.buffer;
    nextKey.shadowUboBuffer = bufferAt(shadowUbos);
    nextKey.localShadowUboBuffer = bufferAt(localShadowUbos);
    nextKey.aoTextureView = viewAt(aoTextureViews);
    nextKey.bloomTextureView = viewAt(bloomTextureViews);
    nextKey.tileGridBuffer = frameIndex < tileGridBuffers.size()
        ? tileGridBuffers[frameIndex].buffer : VK_NULL_HANDLE;
    nextKey.exposureStateBuffer = bufferAt(exposureStateBuffers);
    nextKey.anisotropyView = viewAt(anisotropyViews, f.normal.view);
    nextKey.diffuseTransmissionView = viewAt(diffuseTransmissionViews, f.normal.view);
    nextKey.anisotropyMsaaView = viewAt(anisotropyMsaaViews, f.normalMsaa.view);
    nextKey.diffuseTransmissionMsaaView = viewAt(diffuseTransmissionMsaaViews, f.normalMsaa.view);
    if (previousKey == nextKey) continue;
    previousKey = nextKey;
    if (descriptorBindingEpoch_ != UINT64_MAX) ++descriptorBindingEpoch_;

    VkDescriptorBufferInfo camInfo{cameraBuffer.buffer, 0, sizeof(container::gpu::CameraData)};
    VkDescriptorImageInfo  sampInfo{};
    sampInfo.sampler = gBufferSampler_;

    auto imgInfo = [](VkImageView v, VkImageLayout l) {
      VkDescriptorImageInfo i{}; i.imageView = v; i.imageLayout = l; return i;
    };
    auto albedo   = imgInfo(f.albedo.view,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto normal   = imgInfo(f.normal.view,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto material = imgInfo(f.material.view,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto emissive = imgInfo(f.emissive.view,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto specular = imgInfo(f.specular.view,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto materialLayers = imgInfo(f.materialLayers.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto materialSheen = imgInfo(f.materialSheen.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // Inactive materials never read these fallbacks. Keep all bindings valid
    // without allocating full-resolution outputs for ordinary scenes.
    auto anisotropy = imgInfo(nextKey.anisotropyView,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto diffuseTransmission = imgInfo(nextKey.diffuseTransmissionView,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto depthImg = imgInfo(f.depthSamplingView,
                            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
    auto scColor  = imgInfo(f.sceneColor.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    auto depthPostProcess = imgInfo(f.depthSamplingView,
                                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);

    // Lighting set
    {
      constexpr uint32_t legacyBindingCount = 25;
      std::array<VkWriteDescriptorSet, 27> w{};
      auto set = f.lightingDescriptorSet;
      auto buf = [&](int b, VkDescriptorType t, const VkDescriptorBufferInfo* i) {
        w[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[b].dstSet = set; w[b].dstBinding = b;
        w[b].descriptorCount = 1; w[b].descriptorType = t;
        w[b].pBufferInfo = i;
      };
      auto img = [&](int b, VkDescriptorType t, const VkDescriptorImageInfo* i) {
        w[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[b].dstSet = set; w[b].dstBinding = b;
        w[b].descriptorCount = 1; w[b].descriptorType = t;
        w[b].pImageInfo = i;
      };
      buf(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &camInfo);
      img(1, VK_DESCRIPTOR_TYPE_SAMPLER,        &sampInfo);
      img(2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &albedo);
      img(3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &normal);
      img(4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &material);
      img(5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &emissive);
      img(6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &depthImg);

      // Shadow bindings (7=UBO, 8=atlas, 9=sampler)
      VkDescriptorBufferInfo shadowUboInfo{};
      if (nextKey.shadowUboBuffer != VK_NULL_HANDLE) {
        shadowUboInfo = {nextKey.shadowUboBuffer, 0, sizeof(container::gpu::ShadowData)};
      } else {
        shadowUboInfo = {fallbackShadowDataBuffer_.buffer, 0,
                         sizeof(container::gpu::ShadowData)};
      }
      buf(7, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &shadowUboInfo);

      VkDescriptorImageInfo shadowAtlasInfo{};
      shadowAtlasInfo.imageView = shadowAtlasView;
      shadowAtlasInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (shadowAtlasView == VK_NULL_HANDLE) {
        shadowAtlasInfo.imageView = fallbackShadowAtlas_.view;
        shadowAtlasInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
      img(8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &shadowAtlasInfo);

      VkDescriptorImageInfo shadowSamplerInfo{};
      shadowSamplerInfo.sampler = shadowSampler;
      if (shadowSampler == VK_NULL_HANDLE) {
        shadowSamplerInfo.sampler = fallbackShadowSampler_;
      }
      img(9, VK_DESCRIPTOR_TYPE_SAMPLER, &shadowSamplerInfo);

      VkDescriptorBufferInfo localShadowUboInfo{};
      if (nextKey.localShadowUboBuffer != VK_NULL_HANDLE) {
        localShadowUboInfo = {nextKey.localShadowUboBuffer, 0,
                              sizeof(container::gpu::LocalShadowData)};
      } else {
        localShadowUboInfo = {fallbackLocalShadowDataBuffer_.buffer, 0,
                              sizeof(container::gpu::LocalShadowData)};
      }
      buf(18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &localShadowUboInfo);

      VkDescriptorImageInfo localShadowAtlasInfo{};
      localShadowAtlasInfo.imageView = localShadowAtlasView;
      localShadowAtlasInfo.imageLayout =
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (localShadowAtlasView == VK_NULL_HANDLE) {
        localShadowAtlasInfo.imageView = fallbackLocalShadowAtlas_.view;
        localShadowAtlasInfo.imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
      img(19, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &localShadowAtlasInfo);

      VkDescriptorImageInfo localShadowSamplerInfo{};
      localShadowSamplerInfo.sampler = localShadowSampler;
      if (localShadowSampler == VK_NULL_HANDLE) {
        localShadowSamplerInfo.sampler = fallbackLocalShadowSampler_;
      }
      img(20, VK_DESCRIPTOR_TYPE_SAMPLER, &localShadowSamplerInfo);

      // IBL bindings (10-14)
      VkDescriptorImageInfo irradianceInfo{};
      irradianceInfo.imageView   = irradianceView;
      irradianceInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (irradianceView == VK_NULL_HANDLE) {
        irradianceInfo = albedo;  // fallback
      }
      img(10, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &irradianceInfo);

      VkDescriptorImageInfo prefilteredInfo{};
      prefilteredInfo.imageView   = prefilteredView;
      prefilteredInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (prefilteredView == VK_NULL_HANDLE) {
        prefilteredInfo = albedo;  // fallback
      }
      img(11, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &prefilteredInfo);

      VkDescriptorImageInfo brdfLutInfo{};
      brdfLutInfo.imageView   = brdfLutView;
      brdfLutInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (brdfLutView == VK_NULL_HANDLE) {
        brdfLutInfo = albedo;  // fallback
      }
      img(12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &brdfLutInfo);

      VkDescriptorImageInfo envSamplerInfo{};
      envSamplerInfo.sampler = envSampler;
      if (envSampler == VK_NULL_HANDLE) {
        envSamplerInfo = sampInfo;  // fallback
      }
      img(13, VK_DESCRIPTOR_TYPE_SAMPLER, &envSamplerInfo);

      VkDescriptorImageInfo brdfLutSamplerInfo{};
      brdfLutSamplerInfo.sampler = brdfLutSampler;
      if (brdfLutSampler == VK_NULL_HANDLE) {
        brdfLutSamplerInfo = sampInfo;  // fallback
      }
      img(14, VK_DESCRIPTOR_TYPE_SAMPLER, &brdfLutSamplerInfo);

      // AO bindings (15-16)
      VkDescriptorImageInfo aoInfo{};
      aoInfo.imageView   = nextKey.aoTextureView;
      aoInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      if (aoInfo.imageView == VK_NULL_HANDLE) {
        aoInfo = albedo;  // fallback (will produce 0 but shader defaults to 1.0)
      }
      img(15, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &aoInfo);

      VkDescriptorImageInfo aoSamplerInfo{};
      aoSamplerInfo.sampler = aoSampler;
      if (aoSampler == VK_NULL_HANDLE) {
        aoSamplerInfo = sampInfo;  // fallback
      }
      img(16, VK_DESCRIPTOR_TYPE_SAMPLER, &aoSamplerInfo);
      img(17, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &specular);
      img(21, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &materialLayers);
      img(22, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &materialSheen);
      img(23, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &anisotropy);
      img(24, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &diffuseTransmission);

      vkUpdateDescriptorSets(dev, legacyBindingCount, w.data(), 0, nullptr);
      if (f.lightingMsaaDescriptorSet != VK_NULL_HANDLE) {
        set = f.lightingMsaaDescriptorSet;
        for (auto& write : w) write.dstSet = set;
        const auto msaaColor = [&](VkImageView view) {
          return imgInfo(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        };
        const auto albedoMsaa = msaaColor(f.albedoMsaa.view);
        const auto normalMsaa = msaaColor(f.normalMsaa.view);
        const auto materialMsaa = msaaColor(f.materialMsaa.view);
        const auto emissiveMsaa = msaaColor(f.emissiveMsaa.view);
        const auto depthMsaa = imgInfo(f.depthSamplingViewMsaa, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        const auto specularMsaa = msaaColor(f.specularMsaa.view);
        const auto materialLayersMsaa = msaaColor(f.materialLayersMsaa.view);
        const auto materialSheenMsaa = msaaColor(f.materialSheenMsaa.view);
        const auto anisotropyMsaa = msaaColor(nextKey.anisotropyMsaaView);
        const auto diffuseTransmissionMsaa = msaaColor(nextKey.diffuseTransmissionMsaaView);
        img(2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &albedoMsaa);
        img(3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &normalMsaa);
        img(4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &materialMsaa);
        img(5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &emissiveMsaa);
        img(6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &depthMsaa);
        img(17, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &specularMsaa);
        img(21, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &materialLayersMsaa);
        img(22, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &materialSheenMsaa);
        img(23, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &anisotropyMsaa);
        img(24, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &diffuseTransmissionMsaa);
        img(25, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &depthImg);
        img(26, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &normal);
        vkUpdateDescriptorSets(dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
      }
    }

    // Post-process set
    {
      std::array<VkWriteDescriptorSet, 17> w{};
      auto set = f.postProcessDescriptorSet;
      auto buf = [&](int b, VkDescriptorType t, const VkDescriptorBufferInfo* i) {
        w[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[b].dstSet = set; w[b].dstBinding = b;
        w[b].descriptorCount = 1; w[b].descriptorType = t;
        w[b].pBufferInfo = i;
      };
      auto img = [&](int b, VkDescriptorType t, const VkDescriptorImageInfo* i) {
        w[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[b].dstSet = set; w[b].dstBinding = b;
        w[b].descriptorCount = 1; w[b].descriptorType = t;
        w[b].pImageInfo = i;
      };
      img(0, VK_DESCRIPTOR_TYPE_SAMPLER,        &sampInfo);
      img(1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &scColor);
      img(2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &albedo);
      img(3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &normal);
      img(4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &material);
      img(5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &emissive);
      img(6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  &depthPostProcess);

      // Bloom bindings (7-8)
      VkDescriptorImageInfo bloomInfo{};
      bloomInfo.imageView   = nextKey.bloomTextureView;
      bloomInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      if (bloomInfo.imageView == VK_NULL_HANDLE) {
        bloomInfo = albedo;  // fallback to avoid null descriptor
      }
      img(7, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &bloomInfo);

      VkDescriptorImageInfo bloomSampInfo{};
      bloomSampInfo.sampler = bloomSampler;
      if (bloomSampler == VK_NULL_HANDLE) {
        bloomSampInfo = sampInfo;  // fallback
      }
      img(8, VK_DESCRIPTOR_TYPE_SAMPLER, &bloomSampInfo);

      // Tile grid SSBO (binding 9)
      VkDescriptorBufferInfo tileGridInfo{};
      if (nextKey.tileGridBuffer != VK_NULL_HANDLE && tileGridBufferSize > 0) {
        tileGridInfo = {nextKey.tileGridBuffer, 0, tileGridBufferSize};
      } else {
        tileGridInfo = {fallbackTileGridBuffer_.buffer, 0, sizeof(container::gpu::TileLightGrid)};
      }
      w[9].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      w[9].dstSet = set; w[9].dstBinding = 9;
      w[9].descriptorCount = 1;
      w[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      w[9].pBufferInfo = &tileGridInfo;

      buf(10, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &camInfo);

      VkDescriptorBufferInfo postShadowUboInfo{};
      if (nextKey.shadowUboBuffer != VK_NULL_HANDLE) {
        postShadowUboInfo = {nextKey.shadowUboBuffer, 0, sizeof(container::gpu::ShadowData)};
      } else {
        postShadowUboInfo = {fallbackShadowDataBuffer_.buffer, 0,
                             sizeof(container::gpu::ShadowData)};
      }
      buf(11, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &postShadowUboInfo);

      VkDescriptorImageInfo postShadowAtlasInfo{};
      postShadowAtlasInfo.imageView = shadowAtlasView;
      postShadowAtlasInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (shadowAtlasView == VK_NULL_HANDLE) {
        postShadowAtlasInfo.imageView = fallbackShadowAtlas_.view;
        postShadowAtlasInfo.imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
      img(12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &postShadowAtlasInfo);

      VkDescriptorBufferInfo exposureStateInfo{};
      if (nextKey.exposureStateBuffer != VK_NULL_HANDLE && exposureStateBufferSize > 0) {
        exposureStateInfo = {nextKey.exposureStateBuffer, 0, exposureStateBufferSize};
      }
      if (exposureStateInfo.buffer == VK_NULL_HANDLE) {
        exposureStateInfo = {fallbackExposureStateBuffer_.buffer, 0,
                             sizeof(container::gpu::ExposureStateData)};
      }
      buf(13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &exposureStateInfo);
      // Valid initialized fallbacks while temporal rendering is disabled.
      img(14, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &normal);
      img(15, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &emissive);
      const VkDescriptorBufferInfo captureFallback{f.linearCaptureFallback.buffer, 0, sizeof(glm::vec4)};
      buf(16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &captureFallback);

      vkUpdateDescriptorSets(dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
    }

    // OIT set
    {
      VkDescriptorImageInfo  headInfo{};
      headInfo.imageView   = f.oitHeadPointers.view;
      headInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

      VkDescriptorBufferInfo nodeInfo{f.oitNodeBuffer.buffer, 0,
                                      sizeof(OitNode) * f.oitNodeCapacity};
      VkDescriptorBufferInfo counterInfo{f.oitCounterBuffer.buffer, 0,
                                         kOitCounterBufferSize};
      VkDescriptorBufferInfo metaInfo{f.oitMetadataBuffer.buffer, 0, sizeof(OitMetadata)};

      std::array<VkWriteDescriptorSet, 4> w{};
      auto set = f.oitDescriptorSet;
      w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
              set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  &headInfo,    nullptr, nullptr};
      w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
              set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr,      &nodeInfo, nullptr};
      w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
              set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr,      &counterInfo, nullptr};
      w[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
              set, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr,      &metaInfo, nullptr};
      vkUpdateDescriptorSets(dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
    }
  }
}

// -----------------------------------------------------------------------
// Private helpers
// -----------------------------------------------------------------------
AttachmentImage FrameResourceManager::createAttachment(VkFormat fmt,
                                                        VkImageUsageFlags usage,
                                                        VkImageAspectFlags aspect,
                                                        VkSampleCountFlagBits samples,
                                                        VkExtent2D extent) const {
  AttachmentImage a{};
  a.format = fmt;
  a.samples = samples;
  const VkExtent2D ext = extent.width && extent.height ? extent : sceneExtent_;

  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.imageType   = VK_IMAGE_TYPE_2D;
  ii.format      = fmt;
  ii.extent      = {ext.width, ext.height, 1};
  ii.mipLevels   = 1;
  ii.arrayLayers = 1;
  ii.samples     = samples;
  ii.tiling      = VK_IMAGE_TILING_OPTIMAL;
  ii.usage       = usage;
  ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  VmaAllocationCreateInfo ai{};
  ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

  if (vmaCreateImage(allocationMgr_->memoryManager()->allocator(),
                     &ii, &ai, &a.image, &a.allocation, nullptr) != VK_SUCCESS)
    throw std::runtime_error("failed to create GBuffer attachment image");

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image    = a.image;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format   = fmt;
  vi.subresourceRange = {aspect, 0, 1, 0, 1};

  if (createVulkanImageView(device_->device(), &vi, nullptr, &a.view) != VK_SUCCESS) {
    vmaDestroyImage(allocationMgr_->memoryManager()->allocator(),
                    a.image, a.allocation);
    throw std::runtime_error("failed to create GBuffer attachment view");
  }
  return a;
}

void FrameResourceManager::destroyAttachment(AttachmentImage& a) const {
  if (a.view != VK_NULL_HANDLE) {
    destroyVulkanImageView(device_->device(), a.view, nullptr);
    a.view = VK_NULL_HANDLE;
  }
  if (a.image != VK_NULL_HANDLE && a.allocation != nullptr) {
    vmaDestroyImage(allocationMgr_->memoryManager()->allocator(),
                    a.image, a.allocation);
  }
  a = {};
}

void FrameResourceManager::initializeFrameImages(
    VkImage newFallbackShadow, VkImage newFallbackLocalShadow) const {
  const auto &device = device_->raii();
  const auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo(
      commandPool_, vk::CommandBufferLevel::ePrimary, 1));
  const auto &command = commands.front();
  command.begin(vk::CommandBufferBeginInfo(
      vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
  const VkCommandBuffer cmd = *command;

  constexpr VkImageAspectFlags depthStencil =
      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
  const auto recordInitialTransition =
      [cmd](VkImage image, VkImageAspectFlags aspect, VkImageLayout layout,
            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = dstAccess,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = {aspect, 0u, 1u, 0u, 1u}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dstStage,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
      };

  for (VkImage image : {newFallbackShadow, newFallbackLocalShadow}) {
    if (image != VK_NULL_HANDLE) {
      recordInitialTransition(image, depthStencil,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              VK_ACCESS_SHADER_READ_BIT);
    }
  }
  if (sceneRefractionDepthFallback_.image != VK_NULL_HANDLE) {
    recordInitialTransition(sceneRefractionDepthFallback_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
  }

  for (const auto &frame : frames_) {
    // Forward skips the G-buffer pass. The shared post-process shader and
    // picking still need initialized single-sample resources.
    for (VkImage image : {frame.albedo.image, frame.normal.image,
                          frame.material.image, frame.emissive.image,
                          frame.specular.image, frame.sceneColor.image,
                          frame.pickId.image, frame.opaqueReceiverIds.image, frame.materialLayers.image,
                          frame.materialSheen.image}) {
      recordInitialTransition(image, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_ACCESS_TRANSFER_WRITE_BIT);
      constexpr VkClearColorValue clear{};
      const VkImageMemoryBarrier shaderRead{
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = image,
          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u}};
      vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           &clear, 1, &shaderRead.subresourceRange);
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &shaderRead);
    }
    if (frame.lightingMsaaDescriptorSet != VK_NULL_HANDLE)
      recordInitialTransition(frame.pickIdMsaa.image, VK_IMAGE_ASPECT_COLOR_BIT,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    recordInitialTransition(frame.oitHeadPointers.image, VK_IMAGE_ASPECT_COLOR_BIT,
                            VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                VK_ACCESS_TRANSFER_WRITE_BIT);
    recordInitialTransition(frame.pickDepth.image, depthStencil,
                            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
  }

  command.end();
  const vk::raii::Fence fence(device, vk::FenceCreateInfo{});
  const vk::raii::Queue queue(device, device_->graphicsQueue());
  const vk::CommandBufferSubmitInfo commandInfo(*command);
  vk::SubmitInfo2 submit{};
  submit.commandBufferInfoCount = 1;
  submit.pCommandBufferInfos = &commandInfo;
  queue.submit2(submit, *fence);
  detail::waitForSubmittedUpload(
      [&] {
        if (device.waitForFences(*fence, true, UINT64_MAX) != vk::Result::eSuccess)
          throw std::runtime_error("frame image initialization fence wait failed");
      },
      [&] { queue.waitIdle(); });
}

void FrameResourceManager::writeOitMetadata(FrameResources& frame) const {
  if (frame.oitMetadataBuffer.buffer == VK_NULL_HANDLE) return;
  const VkExtent2D ext = sceneExtent_;
  const OitMetadata meta{frame.oitNodeCapacity, ext.width, ext.height, maxOitNodeCapacity_ + 1u};
  void* mapped = frame.oitMetadataBuffer.allocation_info.pMappedData;
  bool mappedHere = false;
  if (!mapped) {
    if (vmaMapMemory(allocationMgr_->memoryManager()->allocator(),
                     frame.oitMetadataBuffer.allocation, &mapped) != VK_SUCCESS)
      throw std::runtime_error("failed to map OIT metadata buffer");
    mappedHere = true;
  }
  std::memcpy(mapped, &meta, sizeof(meta));
  if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(),
                         frame.oitMetadataBuffer.allocation, 0,
                         sizeof(meta)) != VK_SUCCESS) {
    if (mappedHere)
      vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                     frame.oitMetadataBuffer.allocation);
    throw std::runtime_error("failed to flush OIT metadata buffer");
  }
  if (mappedHere)
    vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                   frame.oitMetadataBuffer.allocation);
}

void FrameResourceManager::publishFrameResourceBindings() {
  resourceRegistry_.clearBindings();

  const VkExtent2D ext = sceneExtent_;
  for (uint32_t frameIndex = 0; frameIndex < frames_.size(); ++frameIndex) {
    FrameResources& f = frames_[frameIndex];

    auto bindImageBinding = [&](RenderTechniqueId technique,
                                std::string_view name,
                                const FrameImageBinding& binding) {
      resourceRegistry_.bindImage(technique, std::string(name), frameIndex,
                                  binding);
    };
    auto bindImage = [&](std::string_view name, const AttachmentImage& image,
                         VkImageUsageFlags usage) {
      bindImageBinding(kDeferredRasterTechnique, name,
                       frameImageBinding(image, ext, usage));
    };
    auto bindSharedImage = [&](std::string_view name,
                               const AttachmentImage& image,
                               VkImageUsageFlags usage) {
      const FrameImageBinding binding = frameImageBinding(image, ext, usage);
      bindImageBinding(kDeferredRasterTechnique, name, binding);
      if (containsName(kForwardRasterSharedImageNames, name)) {
        bindImageBinding(kForwardRasterTechnique, name, binding);
      }
    };
    auto bindBufferBinding = [&](RenderTechniqueId technique,
                                 std::string_view name,
                                 const FrameBufferBinding& binding) {
      resourceRegistry_.bindBuffer(technique, std::string(name), frameIndex,
                                   binding);
    };
    auto bindSharedBuffer = [&](std::string_view name, VkBuffer buffer,
                                VkDeviceSize size, VkBufferUsageFlags usage) {
      const FrameBufferBinding binding = frameBufferBinding(buffer, size, usage);
      bindBufferBinding(kDeferredRasterTechnique, name, binding);
      if (containsName(kForwardRasterSharedBufferNames, name)) {
        bindBufferBinding(kForwardRasterTechnique, name, binding);
      }
    };
    auto bindFramebufferBinding = [&](RenderTechniqueId technique,
                                      std::string_view name,
                                      const FrameFramebufferBinding& binding) {
      resourceRegistry_.bindFramebuffer(technique, std::string(name),
                                        frameIndex, binding);
    };
    auto bindFramebuffer = [&](std::string_view name, RenderingTargetHandle framebuffer,
                               RenderingPassHandle renderPass,
                               uint32_t attachmentCount) {
      bindFramebufferBinding(kDeferredRasterTechnique, name,
                             frameFramebufferBinding(framebuffer, renderPass,
                                                     ext, attachmentCount));
    };
    auto bindSharedFramebuffer = [&](std::string_view name,
                                     RenderingTargetHandle framebuffer,
                                     RenderingPassHandle renderPass,
                                     uint32_t attachmentCount) {
      const FrameFramebufferBinding binding =
          frameFramebufferBinding(framebuffer, renderPass, ext,
                                  attachmentCount);
      bindFramebufferBinding(kDeferredRasterTechnique, name, binding);
      if (containsName(kForwardRasterSharedFramebufferNames, name)) {
        bindFramebufferBinding(kForwardRasterTechnique, name, binding);
      }
    };
    auto bindDescriptorSetBinding = [&](RenderTechniqueId technique,
                                        std::string_view name,
                                        const FrameDescriptorBinding& binding) {
      resourceRegistry_.bindDescriptorSet(technique, std::string(name),
                                          frameIndex, binding);
    };
    auto bindSharedDescriptorSet = [&](std::string_view name,
                                 VkDescriptorSet descriptorSet) {
      const FrameDescriptorBinding binding{.descriptorSet = descriptorSet};
      bindDescriptorSetBinding(kDeferredRasterTechnique, name, binding);
      if (containsName(kForwardRasterSharedDescriptorSetNames, name)) {
        bindDescriptorSetBinding(kForwardRasterTechnique, name, binding);
      }
    };

    bindSharedImage("depth-stencil", f.depthStencil,
              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    bindImageBinding(kForwardRasterTechnique, kBimSelectionStrokeImage,
        frameImageBinding(f.bimSelectionStroke, swapChain_->extent(),
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT));
    const FrameImageBinding depthSamplingBinding =
        frameImageBinding(f.depthStencil.image, f.depthSamplingView,
                          f.depthStencil.format, ext,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          f.depthStencil.samples);
    bindImageBinding(kDeferredRasterTechnique, "depth-sampling-view",
                     depthSamplingBinding);
    bindImageBinding(kForwardRasterTechnique, "depth-sampling-view",
                     depthSamplingBinding);
    bindSharedImage("scene-color", f.sceneColor,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    bindImage("opaque-receiver-ids", f.opaqueReceiverIds, kOpaqueReceiverIdUsage);
    if ((sceneColorMsaaUsage_ & VK_IMAGE_USAGE_SAMPLED_BIT) != 0) {
      bindImageBinding(kForwardRasterTechnique,
                       forwardRasterImageKey(ForwardRasterImageId::SceneColorMsaa),
                       frameImageBinding(f.sceneColorMsaa, ext, sceneColorMsaaUsage_));
    }
    if (f.depthSamplingViewMsaa != VK_NULL_HANDLE) {
      constexpr auto depthUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT;
      const auto depthBinding = frameImageBinding(f.depthStencilMsaa.image, f.depthSamplingViewMsaa,
                                                  f.depthStencilMsaa.format, ext, depthUsage,
                                                  f.depthStencilMsaa.samples);
      bindImageBinding(kForwardRasterTechnique, "scene-depth-msaa", depthBinding);
      bindImageBinding(kDeferredRasterTechnique, "scene-depth-msaa", depthBinding);
    }
    if (deferredLightingMsaaPass_ != VK_NULL_HANDLE) {
      constexpr auto colorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT;
      bindImage("scene-color-msaa", f.sceneColorMsaa, sceneColorMsaaUsage_);
      bindImage("gbuffer-albedo-msaa", f.albedoMsaa, colorUsage);
      bindImage("gbuffer-normal-msaa", f.normalMsaa, colorUsage);
      bindImage("gbuffer-material-msaa", f.materialMsaa, colorUsage);
      bindImage("gbuffer-emissive-msaa", f.emissiveMsaa, colorUsage);
      bindImage("gbuffer-specular-msaa", f.specularMsaa, colorUsage);
      bindImage("gbuffer-material-layers-msaa", f.materialLayersMsaa, colorUsage);
      bindImage("gbuffer-material-sheen-msaa", f.materialSheenMsaa, colorUsage);
      if ((pickIdMsaaUsage_ & VK_IMAGE_USAGE_SAMPLED_BIT) != 0)
        bindImage("pick-id-msaa", f.pickIdMsaa, pickIdMsaaUsage_);
    }
    bindImage("albedo", f.albedo,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindImage("normal", f.normal,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindImage("material", f.material,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindImage("emissive", f.emissive,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindImage("specular", f.specular,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindImage("material-layers", f.materialLayers,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindImage("material-sheen", f.materialSheen,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT);
    bindSharedImage("pick-id", f.pickId,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    bindSharedImage("pick-depth", f.pickDepth,
              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    bindSharedImage("oit-head-pointers", f.oitHeadPointers,
              VK_IMAGE_USAGE_STORAGE_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    bindSharedBuffer("oit-node-buffer", f.oitNodeBuffer.buffer,
               sizeof(OitNode) * f.oitNodeCapacity,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    bindSharedBuffer("oit-counter-buffer", f.oitCounterBuffer.buffer,
               kOitCounterBufferSize,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                   VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    bindSharedBuffer("oit-metadata-buffer", f.oitMetadataBuffer.buffer,
               sizeof(OitMetadata), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);

    bindSharedDescriptorSet("frame-lighting-descriptor-set",
                      f.lightingDescriptorSet);
    if (f.lightingMsaaDescriptorSet != VK_NULL_HANDLE)
      bindSharedDescriptorSet("frame-lighting-msaa-descriptor-set", f.lightingMsaaDescriptorSet);
    bindSharedDescriptorSet("post-process-descriptor-set",
                      f.postProcessDescriptorSet);
    bindSharedDescriptorSet("oit-descriptor-set", f.oitDescriptorSet);

    const uint32_t depthAttachmentCount =
        sampleCount_ == VK_SAMPLE_COUNT_1_BIT ? 1u : 2u;
    const uint32_t gBufferAttachmentCount =
        sampleCount_ == VK_SAMPLE_COUNT_1_BIT ? 9u : 17u;

    bindSharedFramebuffer("depth-prepass-framebuffer", f.depthPrepassFramebuffer,
                    depthPrepassPass_, depthAttachmentCount);
    bindSharedFramebuffer("bim-depth-prepass-framebuffer",
                    f.bimDepthPrepassFramebuffer, bimDepthPrepassPass_,
                    depthAttachmentCount);
    bindFramebuffer("gbuffer-framebuffer", f.gBufferFramebuffer, gBufferPass_,
                    gBufferAttachmentCount);
    bindFramebuffer("bim-gbuffer-framebuffer", f.bimGBufferFramebuffer,
                    bimGBufferPass_, gBufferAttachmentCount);
    bindSharedFramebuffer("transparent-pick-framebuffer",
                    f.transparentPickFramebuffer, transparentPickPass_, 2u);
    bindSharedFramebuffer("lighting-framebuffer", f.lightingFramebuffer,
                    lightingPass_, 2u);
    if (deferredLightingMsaaPass_ != VK_NULL_HANDLE) {
      bindFramebuffer("lighting-framebuffer-msaa", f.deferredLightingMsaaFramebuffer,
                      deferredLightingMsaaPass_, 3u);
    }
    bindFramebufferBinding(kForwardRasterTechnique, "lighting-framebuffer",
        frameFramebufferBinding(f.forwardLightingFramebuffer,
                                forwardLightingPass_, ext,
                                sampleCount_ == VK_SAMPLE_COUNT_1_BIT ? 2u : 3u));
    bindFramebufferBinding(kForwardRasterTechnique, "transparent-lighting-framebuffer",
        frameFramebufferBinding(f.forwardTransparentFramebuffer,
                                forwardTransparentPass_, ext, 2u));
    bindSharedFramebuffer("transform-gizmo-framebuffer",
                    f.transformGizmoFramebuffer, transformGizmoPass_, 1u);
  }
}

void FrameResourceManager::ensureFallbackTileGridBuffer() {
  if (fallbackTileGridBuffer_.buffer != VK_NULL_HANDLE) return;

  fallbackTileGridBuffer_ = allocationMgr_->createBuffer(
      sizeof(container::gpu::TileLightGrid),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      VMA_MEMORY_USAGE_AUTO,
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
          VMA_ALLOCATION_CREATE_MAPPED_BIT);

  const container::gpu::TileLightGrid fallbackTile{};
  void* mapped = fallbackTileGridBuffer_.allocation_info.pMappedData;
  bool mappedHere = false;
  if (!mapped) {
    if (vmaMapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackTileGridBuffer_.allocation, &mapped) != VK_SUCCESS)
      throw std::runtime_error("failed to map fallback tile grid buffer");
    mappedHere = true;
  }
  std::memcpy(mapped, &fallbackTile, sizeof(fallbackTile));
  if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(),
                         fallbackTileGridBuffer_.allocation, 0,
                         sizeof(fallbackTile)) != VK_SUCCESS) {
    if (mappedHere)
      vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackTileGridBuffer_.allocation);
    throw std::runtime_error("failed to flush fallback tile grid buffer");
  }
  if (mappedHere)
    vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                   fallbackTileGridBuffer_.allocation);
}

void FrameResourceManager::ensureFallbackExposureStateBuffer() {
  if (fallbackExposureStateBuffer_.buffer != VK_NULL_HANDLE) return;

  fallbackExposureStateBuffer_ = allocationMgr_->createBuffer(
      sizeof(container::gpu::ExposureStateData),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      VMA_MEMORY_USAGE_AUTO,
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
          VMA_ALLOCATION_CREATE_MAPPED_BIT);

  container::gpu::ExposureStateData fallbackExposure{};
  fallbackExposure.exposure = 0.25f;
  fallbackExposure.averageLuminance = 0.18f;
  fallbackExposure.targetExposure = 0.25f;
  fallbackExposure.initialized = 0.0f;
  void* mapped = fallbackExposureStateBuffer_.allocation_info.pMappedData;
  bool mappedHere = false;
  if (!mapped) {
    if (vmaMapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackExposureStateBuffer_.allocation,
                     &mapped) != VK_SUCCESS)
      throw std::runtime_error("failed to map fallback exposure state buffer");
    mappedHere = true;
  }
  std::memcpy(mapped, &fallbackExposure, sizeof(fallbackExposure));
  if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(),
                         fallbackExposureStateBuffer_.allocation, 0,
                         sizeof(fallbackExposure)) != VK_SUCCESS) {
    if (mappedHere)
      vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackExposureStateBuffer_.allocation);
    throw std::runtime_error("failed to flush fallback exposure state buffer");
  }
  if (mappedHere)
    vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                   fallbackExposureStateBuffer_.allocation);
}

void FrameResourceManager::ensureFallbackShadowDataBuffer() {
  if (fallbackShadowDataBuffer_.buffer != VK_NULL_HANDLE) return;

  fallbackShadowDataBuffer_ = allocationMgr_->createBuffer(
      sizeof(container::gpu::ShadowData),
      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
      VMA_MEMORY_USAGE_AUTO,
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
          VMA_ALLOCATION_CREATE_MAPPED_BIT);

  container::gpu::ShadowData fallbackShadow{};
  for (auto& cascade : fallbackShadow.cascades) {
    cascade.viewProj = glm::mat4(0.0f);
  }
  fallbackShadow.softShadowSettings.x = 0.0f;
  fallbackShadow.contactShadowSettings.x = 0.0f;

  void* mapped = fallbackShadowDataBuffer_.allocation_info.pMappedData;
  bool mappedHere = false;
  if (!mapped) {
    if (vmaMapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackShadowDataBuffer_.allocation,
                     &mapped) != VK_SUCCESS)
      throw std::runtime_error("failed to map fallback shadow buffer");
    mappedHere = true;
  }
  std::memcpy(mapped, &fallbackShadow, sizeof(fallbackShadow));
  if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(),
                         fallbackShadowDataBuffer_.allocation, 0,
                         sizeof(fallbackShadow)) != VK_SUCCESS) {
    if (mappedHere)
      vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackShadowDataBuffer_.allocation);
    throw std::runtime_error("failed to flush fallback shadow buffer");
  }
  if (mappedHere)
    vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                   fallbackShadowDataBuffer_.allocation);
}

void FrameResourceManager::ensureFallbackShadowResources() {
  ensureFallbackShadowDataBuffer();

  if (fallbackShadowAtlas_.image != VK_NULL_HANDLE &&
      fallbackShadowAtlas_.format != formats_.depthStencil) {
    destroyAttachment(fallbackShadowAtlas_);
  }

  if (fallbackShadowAtlas_.image == VK_NULL_HANDLE) {
    AttachmentImage atlas{};
    atlas.format = formats_.depthStencil;

    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = formats_.depthStencil;
    imageInfo.extent = {1u, 1u, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo allocationInfo{};
    allocationInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    if (vmaCreateImage(allocationMgr_->memoryManager()->allocator(),
                       &imageInfo, &allocationInfo, &atlas.image,
                       &atlas.allocation, nullptr) != VK_SUCCESS) {
      throw std::runtime_error(
          "failed to create fallback shadow atlas image");
    }

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = atlas.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewInfo.format = formats_.depthStencil;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};

    if (createVulkanImageView(device_->device(), &viewInfo, nullptr, &atlas.view) !=
        VK_SUCCESS) {
      vmaDestroyImage(allocationMgr_->memoryManager()->allocator(),
                      atlas.image, atlas.allocation);
      throw std::runtime_error(
          "failed to create fallback shadow atlas view");
    }

    fallbackShadowAtlas_ = atlas;
  }

  if (fallbackShadowSampler_ == VK_NULL_HANDLE) {
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    samplerInfo.compareEnable = VK_TRUE;
    samplerInfo.compareOp = VK_COMPARE_OP_GREATER;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;

    if (createOwnedSampler(device_->device(), &samplerInfo, nullptr,
                        &fallbackShadowSampler_) != VK_SUCCESS) {
      throw std::runtime_error(
          "failed to create fallback shadow sampler");
    }
  }
}

void FrameResourceManager::ensureFallbackLocalShadowDataBuffer() {
  if (fallbackLocalShadowDataBuffer_.buffer != VK_NULL_HANDLE) return;

  fallbackLocalShadowDataBuffer_ = allocationMgr_->createBuffer(
      sizeof(container::gpu::LocalShadowData),
      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
      VMA_MEMORY_USAGE_AUTO,
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
          VMA_ALLOCATION_CREATE_MAPPED_BIT);

  const container::gpu::LocalShadowData fallbackLocalShadow{};
  void* mapped = fallbackLocalShadowDataBuffer_.allocation_info.pMappedData;
  bool mappedHere = false;
  if (!mapped) {
    if (vmaMapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackLocalShadowDataBuffer_.allocation,
                     &mapped) != VK_SUCCESS)
      throw std::runtime_error("failed to map fallback local shadow buffer");
    mappedHere = true;
  }
  std::memcpy(mapped, &fallbackLocalShadow, sizeof(fallbackLocalShadow));
  if (vmaFlushAllocation(allocationMgr_->memoryManager()->allocator(),
                         fallbackLocalShadowDataBuffer_.allocation, 0,
                         sizeof(fallbackLocalShadow)) != VK_SUCCESS) {
    if (mappedHere)
      vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                     fallbackLocalShadowDataBuffer_.allocation);
    throw std::runtime_error("failed to flush fallback local shadow buffer");
  }
  if (mappedHere)
    vmaUnmapMemory(allocationMgr_->memoryManager()->allocator(),
                   fallbackLocalShadowDataBuffer_.allocation);
}

void FrameResourceManager::ensureFallbackLocalShadowResources() {
  ensureFallbackLocalShadowDataBuffer();

  if (fallbackLocalShadowAtlas_.image != VK_NULL_HANDLE &&
      fallbackLocalShadowAtlas_.format != formats_.depthStencil) {
    destroyAttachment(fallbackLocalShadowAtlas_);
  }

  if (fallbackLocalShadowAtlas_.image == VK_NULL_HANDLE) {
    AttachmentImage atlas{};
    atlas.format = formats_.depthStencil;

    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = formats_.depthStencil;
    imageInfo.extent = {1u, 1u, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo allocationInfo{};
    allocationInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    if (vmaCreateImage(allocationMgr_->memoryManager()->allocator(),
                       &imageInfo, &allocationInfo, &atlas.image,
                       &atlas.allocation, nullptr) != VK_SUCCESS) {
      throw std::runtime_error(
          "failed to create fallback local shadow atlas image");
    }

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = atlas.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    viewInfo.format = formats_.depthStencil;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};

    if (createVulkanImageView(device_->device(), &viewInfo, nullptr, &atlas.view) !=
        VK_SUCCESS) {
      vmaDestroyImage(allocationMgr_->memoryManager()->allocator(),
                      atlas.image, atlas.allocation);
      throw std::runtime_error(
          "failed to create fallback local shadow atlas view");
    }

    fallbackLocalShadowAtlas_ = atlas;
  }

  if (fallbackLocalShadowSampler_ == VK_NULL_HANDLE) {
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    samplerInfo.compareEnable = VK_TRUE;
    samplerInfo.compareOp = VK_COMPARE_OP_GREATER;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;

    if (createOwnedSampler(device_->device(), &samplerInfo, nullptr,
                        &fallbackLocalShadowSampler_) != VK_SUCCESS) {
      throw std::runtime_error(
          "failed to create fallback local shadow sampler");
    }
  }
}

}  // namespace container::renderer
