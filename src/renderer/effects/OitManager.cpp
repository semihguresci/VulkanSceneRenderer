#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/bim/BimLightingOverlayRecorder.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/deferred/DeferredRasterPipelineBridge.h"
#include "Container/renderer/effects/OpenVdbVolumeRenderer.h"
#include "Container/renderer/effects/ScreenReflectionPass.h"
#include "Container/renderer/effects/VolumetricFogPass.h"
#include "Container/renderer/forward/ForwardRasterPipelineBridge.h"
#include "Container/renderer/lighting/LightingManager.h"
#include "Container/renderer/resources/FrameResourceManager.h"
#include "Container/renderer/scene/PbrAuxiliaryPass.h"
#include "Container/renderer/temporal/TemporalManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/PipelineManager.h"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

bool passEnabled(const FrameRecordParams& frame, RenderPassId id) {
  const auto* graph = frame.services.renderGraph;
  const auto* pass = graph ? graph->findPass(id) : nullptr;
  return pass && pass->enabled;
}

bool fogScheduled(const FrameRecordParams& frame) {
  const auto* fog = frame.services.volumetricFogPass;
  return passEnabled(frame, RenderPassId::VolumetricFog) && fog && fog->ready(frame);
}

bool canCombineVolumeFog(const FrameRecordParams& frame) {
  const auto mode = frame.volumetricFog.settings.mode;
  const auto* volume = frame.services.openVdbVolumeRenderer;
  return (mode == VolumetricFogMode::Low || mode == VolumetricFogMode::High) &&
      passEnabled(frame, RenderPassId::VolumetricFogPrepare) && passEnabled(frame, RenderPassId::OpenVdbVolume) &&
      volume && volume->supportsCombinedFog(frame);
}

} // namespace

bool usesMultisampleOit(const FrameRecordParams& frame) {
  constexpr auto forward = RenderTechniqueId::ForwardRaster;
  constexpr auto deferred = RenderTechniqueId::DeferredRaster;
  const auto technique = frame.runtime.activeTechnique;
  using View = container::ui::GBufferViewMode;
  const auto mode = static_cast<View>(frame.debug.displayMode);
  if ((technique != forward && technique != deferred) ||
      (mode != View::Lit && mode != View::Overview && mode != View::Transparency && mode != View::Revealage) ||
      frame.debug.fullWireframe() ||
      temporalSceneColorLayout(frame) == VK_IMAGE_LAYOUT_GENERAL)
    return false;

  if (frame.gaussianSplats.hasDraws() && frame.services.gaussianSplatPass &&
      !frame.services.gaussianSplatPass->supportsMultisampleGather())
    return false;
  // Radiance fields march against resolved opaque depth and reserve one node per pixel.
  if (frame.radianceFields.hasDraws())
    return false;

  const auto* color = frame.imageBinding(technique, "scene-color-msaa");
  if (color == nullptr || color->image == VK_NULL_HANDLE || color->view == VK_NULL_HANDLE ||
      color->samples == VK_SAMPLE_COUNT_1_BIT || color->format != VK_FORMAT_R16G16B16A16_SFLOAT ||
      (color->usage & VK_IMAGE_USAGE_SAMPLED_BIT) == 0)
    return false;

  const auto enabled = [&frame](RenderPassId id) { return passEnabled(frame, id); };
  if (!enabled(RenderPassId::Lighting))
    return false;
  const auto* fog = frame.services.volumetricFogPass;
  const bool fogActive = fogScheduled(frame);
  const auto* volume = frame.services.openVdbVolumeRenderer;
  const bool volumeActive = enabled(RenderPassId::OpenVdbVolume) && volume && volume->records(frame);
  if (fogActive && (!enabled(RenderPassId::DepthPrepass) || !fog->supportsMultisampleComposite(frame)))
    return false;
  if (volumeActive && (!enabled(RenderPassId::DepthPrepass) || !volume->supportsMultisampleComposite(frame) ||
                       (fogActive && !canCombineVolumeFog(frame))))
    return false;

  const bool multisampleBimOverlays =
      enabled(RenderPassId::OitClear) && enabled(RenderPassId::OitResolve);
  // The standalone Transparency and Revealage views resolve only the scene's
  // transparent layers. Display-only linework and highlights cannot affect them.
  if (!frame.screenshot.sceneLinear && (mode == View::Lit || mode == View::Overview)) {
    const bool wireframeNeedsSingleSample =
        (frame.debug.wireframe.enabled || frame.bim.technicalElevation.enabled) &&
        !presentsBimTechnicalLines(frame) &&
        !(multisampleBimOverlays && hasMultisampleRasterWireframeOverlayDraws(frame));
    const bool diagnosticsNeedSingleSample =
        (frame.debug.geometryOverlay || frame.debug.normalValidation.enabled) &&
        !(multisampleBimOverlays && hasMultisampleRasterEditorDiagnosticDraws(frame));
    if (wireframeNeedsSingleSample || diagnosticsNeedSingleSample ||
        hasBimRasterDisplayOverlays(frame, multisampleBimOverlays))
      return false;
  }
  if (hasBimNativeDrawsRequiringSingleSample(frame, multisampleBimOverlays))
    return false;

  if (technique == forward)
    return forwardRasterPipelineReady(frame, ForwardRasterPipelineId::TransparentMsaa) &&
           forwardRasterPipelineReady(frame, ForwardRasterPipelineId::TransparentMsaaFrontCull) &&
           forwardRasterPipelineReady(frame, ForwardRasterPipelineId::TransparentMsaaNoCull);

  const auto* reflections = frame.services.screenReflectionPass;
  const bool reflectionsScheduled = enabled(RenderPassId::ScreenReflections) &&
      !frame.debug.fullWireframe() && reflections && reflections->ready(frame);
  if (reflectionsScheduled && !reflections->multisampleColorReady(frame))
    return false;

  if (!enabled(RenderPassId::DepthPrepass) || !enabled(RenderPassId::GBuffer) ||
      !enabled(RenderPassId::DepthToReadOnly) ||
      !frame.imageBinding(deferred, "scene-depth-msaa") ||
      !frame.framebuffer(deferred, "lighting-framebuffer-msaa") ||
      !frame.descriptorSet(deferred, "frame-lighting-msaa-descriptor-set") ||
      !deferredRasterMultisampleDirectionalPipeline(frame) ||
      !frame.pipelineHandle(deferred, "transparent-msaa") ||
      !frame.pipelineHandle(deferred, "transparent-msaa-front-cull") ||
      !frame.pipelineHandle(deferred, "transparent-msaa-no-cull"))
    return false;

  const auto* auxiliary = frame.services.pbrAuxiliaryPass;
  if (auxiliary && auxiliary->ready() && (!enabled(RenderPassId::PbrAuxiliary) ||
                                          !auxiliary->anisotropyMsaaView(frame.runtime.imageIndex) ||
                                          !auxiliary->diffuseTransmissionMsaaView(frame.runtime.imageIndex)))
    return false;

  const auto* lighting = frame.services.lightingManager;
  return frame.debug.debugDirectionalOnly || (lighting &&
      (lighting->pointLightsSsbo().empty() ||
       (enabled(RenderPassId::TileCull) && lighting->isTiledLightingReady() &&
        lighting->supportsMultisampledTileCull() &&
        frame.descriptorSet(deferred, "tiled-lighting-descriptor-set") &&
        deferredRasterMultisampleTiledPipeline(frame))));
}

bool usesCombinedVolumeFog(const FrameRecordParams& frame) {
  return fogScheduled(frame) && canCombineVolumeFog(frame) && usesMultisampleOit(frame);
}

OitSampleColor oitSampleColor(const FrameRecordParams& frame) {
  if (!usesMultisampleOit(frame))
    return {};

  const auto* graph = frame.services.renderGraph;
  const auto* reflections = frame.services.screenReflectionPass;
  // The graph reports structural activity during readiness and current-frame
  // activity while recording. A skipped reflection pass has no array to read.
  if (reflections && graph->isPassActive(RenderPassId::ScreenReflections) &&
      reflections->multisampleColorReady(frame)) {
    const auto imageIndex = frame.runtime.imageIndex;
    return {reflections->multisampleColorImage(imageIndex), reflections->multisampleColorView(imageIndex), true};
  }

  const auto& color = *frame.imageBinding(frame.runtime.activeTechnique, "scene-color-msaa");
  return {color.image, color.view, false};
}

bool multisampleEffectCompositesOit(const FrameRecordParams& frame) {
  const auto* graph = frame.services.renderGraph;
  if (!graph)
    return false;
  if (graph->isPassActive(RenderPassId::VolumetricFog))
    return usesMultisampleOit(frame);

  const auto* volume = frame.services.openVdbVolumeRenderer;
  return volume && graph->isPassActive(RenderPassId::OpenVdbVolume) && volume->supportsMultisampleComposite(frame) &&
         usesMultisampleOit(frame);
}

OitNativeComposeInputs oitNativeComposeInputs(const FrameRecordParams& frame) {
  const auto technique = frame.runtime.activeTechnique;
  const auto* color = frame.imageBinding(technique, "scene-color");
  const auto* heads = frame.imageBinding(technique, "oit-head-pointers");
  const auto* nodes = frame.bufferBinding(technique, "oit-node-buffer");
  const auto* metadata = frame.bufferBinding(technique, "oit-metadata-buffer");
  if (!color || !heads || !nodes || !metadata ||
      color->extent.width != heads->extent.width ||
      color->extent.height != heads->extent.height ||
      color->format != VK_FORMAT_R16G16B16A16_SFLOAT ||
      heads->format != VK_FORMAT_R32_UINT ||
      (color->usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0 ||
      (heads->usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0 ||
      (nodes->usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) == 0 ||
      (metadata->usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) == 0 ||
      metadata->size < sizeof(OitMetadata))
    return {};

  const auto sampleColor = oitSampleColor(frame);
  return {.imageIndex = frame.runtime.imageIndex,
          .sceneColor = color->image,
          .sceneColorView = color->view,
          .extent = {color->extent.width, color->extent.height},
          .headPointerImage = heads->image,
          .headPointerView = heads->view,
          .nodeBuffer = nodes->buffer,
          .nodeBufferSize = nodes->size,
          .metadataBuffer = metadata->buffer,
          .multisampleColor = sampleColor.layered ? VK_NULL_HANDLE : sampleColor.image,
          .multisampleColorView = sampleColor.layered ? VK_NULL_HANDLE : sampleColor.view,
          .layeredSampleColorView = sampleColor.layered ? sampleColor.view : VK_NULL_HANDLE};
}

VkBufferMemoryBarrier2 makeOitCounterReadBarrier(VkBuffer counterBuffer) {
  // The retired frame's mapped counter is also read by the host. Include the
  // transfer clear, which is the last write when no fragments reach the pool.
  return {
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_2_CLEAR_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                       VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_2_HOST_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                       VK_ACCESS_2_HOST_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = counterBuffer,
      .size = kOitCounterBufferSize};
}

uint64_t requiredOitNodeCapacityAfterOverflow(
    std::span<const uint32_t, kOitCounterWordCount> counters,
    uint32_t currentCapacity) {
  if (counters[kOitCounterOverflowIndex] == 0)
    return 0;

  uint64_t required = uint64_t{currentCapacity} + 1;
  for (uint32_t stripe = 0; stripe < kOitCounterStripeCount; ++stripe) {
    const uint32_t attempts = counters[stripe];
    if (attempts == 0)
      continue;
    // Stripe s allocates nodes s, s + stripeCount, and so on. Capacity is
    // one past the largest attempted index across the stripes.
    const uint64_t stripeRequired =
        uint64_t{attempts - 1} * kOitCounterStripeCount + stripe + 1;
    required = std::max(required, stripeRequired);
  }
  return required;
}

OitManager::OitManager(std::shared_ptr<container::gpu::VulkanDevice> device)
    : device_(std::move(device)) {}

OitManager::~OitManager() {
  if (pipelines_ == nullptr)
    return;
  layeredSampleComposePipeline_.reset();
  multisampleComposePipeline_.reset();
  composePipeline_.reset();
  pipelines_->destroyDescriptorPool(composePool_);
  pipelines_->destroyPipelineLayout(composeLayout_);
  pipelines_->destroyDescriptorSetLayout(composeSetLayout_);
}

void OitManager::prepareNativeComposeResources(
    container::gpu::PipelineManager& pipelines,
    const std::filesystem::path& shaderRoot, uint32_t imageCount) {
  if (imageCount == 0 || imageCount > std::numeric_limits<uint32_t>::max() / 2)
    throw std::invalid_argument("Invalid native OIT composition image count");
  if (pipelines_ != nullptr && pipelines_ != &pipelines)
    throw std::invalid_argument("Cannot replace the native OIT pipeline manager");
  pipelines_ = &pipelines;

  if (composeSetLayout_ == VK_NULL_HANDLE) {
    composeSetLayout_ = pipelines.createDescriptorSetLayout(
        {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
         {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
         {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
         {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
         {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}},
        {});
  }
  if (composeLayout_ == VK_NULL_HANDLE)
    composeLayout_ = pipelines.createPipelineLayout({composeSetLayout_}, {});
  if (composePipeline_ == VK_NULL_HANDLE) {
    composePipeline_ = pipelines.createComputePipeline(
        shaderRoot / "spv_shaders" / "oit_native_compose.comp.spv",
        composeLayout_, "oit-native-compose");
  }
  if (device_->enabledFeatures().sampleRateShading) {
    if (multisampleComposePipeline_ == VK_NULL_HANDLE) {
      multisampleComposePipeline_ = pipelines.createComputePipeline(
          shaderRoot / "spv_shaders" / "oit_native_compose_msaa.comp.spv",
          composeLayout_, "oit-native-compose-msaa");
    }
    if (layeredSampleComposePipeline_ == VK_NULL_HANDLE) {
      layeredSampleComposePipeline_ = pipelines.createComputePipeline(
          shaderRoot / "spv_shaders" / "oit_native_compose_msaa_layers.comp.spv",
          composeLayout_, "oit-native-compose-msaa-layers");
    }
  }
  if (composeSets_.size() == imageCount)
    return;

  const std::vector<VkDescriptorSetLayout> layouts(imageCount, composeSetLayout_);
  std::vector<VkDescriptorSet> sets(imageCount);
  VkDescriptorPool pool = pipelines.createDescriptorPool(
      {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * imageCount},
       {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, imageCount},
       {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, imageCount},
       {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, imageCount}}, imageCount);
  const VkDescriptorSetAllocateInfo allocation{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool,
      .descriptorSetCount = imageCount,
      .pSetLayouts = layouts.data()};
  if (vkAllocateDescriptorSets(device_->device(), &allocation, sets.data()) != VK_SUCCESS) {
    pipelines.destroyDescriptorPool(pool);
    throw std::runtime_error("Failed to allocate native OIT composition descriptors");
  }
  pipelines.destroyDescriptorPool(composePool_);
  composePool_ = pool;
  composeSets_ = std::move(sets);
}

bool OitManager::nativeCompositionReady(const OitNativeComposeInputs& inputs) const {
  const bool attachmentSamples = inputs.multisampleColor != VK_NULL_HANDLE;
  const bool layeredSamples = inputs.layeredSampleColorView != VK_NULL_HANDLE;
  const bool samplesReady = layeredSamples
      ? !attachmentSamples && layeredSampleComposePipeline_ != VK_NULL_HANDLE
      : !attachmentSamples || (multisampleComposePipeline_ != VK_NULL_HANDLE &&
                               inputs.multisampleColorView != VK_NULL_HANDLE);
  return composePipeline_ != VK_NULL_HANDLE && inputs.imageIndex < composeSets_.size() &&
         inputs.sceneColor != VK_NULL_HANDLE && inputs.sceneColorView != VK_NULL_HANDLE &&
         inputs.extent.width > 0 && inputs.extent.height > 0 &&
         inputs.headPointerImage != VK_NULL_HANDLE && inputs.headPointerView != VK_NULL_HANDLE &&
         inputs.nodeBuffer != VK_NULL_HANDLE && inputs.nodeBufferSize >= sizeof(OitNode) &&
         inputs.metadataBuffer != VK_NULL_HANDLE && samplesReady;
}

bool OitManager::recordNativeComposition(
    VkCommandBuffer cmd, const OitNativeComposeInputs& inputs) const {
  if (cmd == VK_NULL_HANDLE || !nativeCompositionReady(inputs))
    return false;

  const bool attachmentSamples = inputs.multisampleColor != VK_NULL_HANDLE;
  const bool layeredSamples = inputs.layeredSampleColorView != VK_NULL_HANDLE;
  const VkDescriptorSet set = composeSets_[inputs.imageIndex];
  const VkDescriptorImageInfo sceneColor{VK_NULL_HANDLE, inputs.sceneColorView, VK_IMAGE_LAYOUT_GENERAL};
  const VkDescriptorImageInfo heads{VK_NULL_HANDLE, inputs.headPointerView, VK_IMAGE_LAYOUT_GENERAL};
  const VkDescriptorBufferInfo nodes{inputs.nodeBuffer, 0, inputs.nodeBufferSize};
  const VkDescriptorBufferInfo metadata{inputs.metadataBuffer, 0, sizeof(OitMetadata)};
  const VkDescriptorImageInfo sampleColor{
      VK_NULL_HANDLE, layeredSamples ? inputs.layeredSampleColorView : inputs.multisampleColorView,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  const std::array<VkWriteDescriptorSet, 5> writes{{
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sceneColor, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &heads, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &nodes, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1,
       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &metadata, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 4, 0, 1,
       VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &sampleColor, nullptr, nullptr}}};
  vkUpdateDescriptorSets(device_->device(), attachmentSamples || layeredSamples ? 5u : 4u,
                         writes.data(), 0, nullptr);

  constexpr VkImageSubresourceRange colorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  constexpr auto storageRead = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
  constexpr auto storageWrite = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
  constexpr auto oitProducerStages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | compute;

  // Lighting writes HDR and the lists. Fog can update both, and OpenVDB can
  // consume heads. Wait for the clear even where no fragment inserted a node.
  const std::array<VkImageMemoryBarrier2, 3> images{{
      {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
       .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | compute,
       .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | storageRead | storageWrite,
       .dstStageMask = compute,
       .dstAccessMask = storageRead | storageWrite,
       .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
       .newLayout = VK_IMAGE_LAYOUT_GENERAL,
       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .image = inputs.sceneColor,
       .subresourceRange = colorRange},
      {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
       .srcStageMask = oitProducerStages | VK_PIPELINE_STAGE_2_CLEAR_BIT,
       .srcAccessMask = storageWrite | VK_ACCESS_2_TRANSFER_WRITE_BIT,
       .dstStageMask = compute,
       .dstAccessMask = storageRead,
       .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
       .newLayout = VK_IMAGE_LAYOUT_GENERAL,
       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .image = inputs.headPointerImage,
       .subresourceRange = colorRange},
      {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
       .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
       .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
       .dstStageMask = compute,
       .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
       .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
       .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .image = inputs.multisampleColor,
       .subresourceRange = colorRange}}};
  const VkBufferMemoryBarrier2 nodeBarrier{
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
      .srcStageMask = oitProducerStages,
      .srcAccessMask = storageWrite,
      .dstStageMask = compute,
      .dstAccessMask = storageRead,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = inputs.nodeBuffer,
      .size = inputs.nodeBufferSize};
  const VkDependencyInfo before{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .bufferMemoryBarrierCount = 1,
      .pBufferMemoryBarriers = &nodeBarrier,
      .imageMemoryBarrierCount = attachmentSamples ? 3u : 2u,
      .pImageMemoryBarriers = images.data()};
  vkCmdPipelineBarrier2(cmd, &before);

  VkPipeline pipeline = attachmentSamples ? multisampleComposePipeline_ : composePipeline_;
  if (layeredSamples)
    pipeline = layeredSampleComposePipeline_;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, composeLayout_,
                          0, 1, &set, 0, nullptr);
  vkCmdDispatch(cmd, (inputs.extent.width + 7) / 8,
                (inputs.extent.height + 7) / 8, 1);

  std::array<VkImageMemoryBarrier2, 2> afterImages{images[0], images[2]};
  auto& colorReady = afterImages[0];
  colorReady.srcStageMask = compute;
  colorReady.srcAccessMask = storageWrite;
  colorReady.dstStageMask = compute | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
  colorReady.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  std::swap(colorReady.oldLayout, colorReady.newLayout);
  auto& multisampleReady = afterImages[1];
  multisampleReady.srcStageMask = compute;
  multisampleReady.srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  multisampleReady.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  multisampleReady.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
  std::swap(multisampleReady.oldLayout, multisampleReady.newLayout);
  const VkDependencyInfo after{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = attachmentSamples ? 2u : 1u,
      .pImageMemoryBarriers = afterImages.data()};
  vkCmdPipelineBarrier2(cmd, &after);
  return true;
}

void OitManager::clearResources(VkCommandBuffer cmd,
                                const OitFrameResources& resources,
                                uint32_t invalidNodeIndex) const {
  if (cmd == VK_NULL_HANDLE ||
      resources.headPointerImage == VK_NULL_HANDLE ||
      resources.counterBuffer == VK_NULL_HANDLE) {
    return;
  }

  VkImageMemoryBarrier headClear{};
  headClear.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  headClear.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
  headClear.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
  headClear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  headClear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  headClear.image               = resources.headPointerImage;
  headClear.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  headClear.srcAccessMask       = 0;
  headClear.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;

  VkBufferMemoryBarrier counterClear{};
  counterClear.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  counterClear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  counterClear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  counterClear.buffer              = resources.counterBuffer;
  counterClear.offset              = 0;
  counterClear.size                = kOitCounterBufferSize;
  counterClear.srcAccessMask       = 0;
  counterClear.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                       1, &counterClear, 1, &headClear);

  VkClearColorValue clearColor{};
  clearColor.uint32[0] = invalidNodeIndex;
  const VkImageSubresourceRange clearRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(cmd, resources.headPointerImage,
                       VK_IMAGE_LAYOUT_GENERAL, &clearColor, 1, &clearRange);
  vkCmdFillBuffer(cmd, resources.counterBuffer, 0, kOitCounterBufferSize, 0u);

  VkImageMemoryBarrier headReady = headClear;
  headReady.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  headReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

  VkBufferMemoryBarrier counterReady = counterClear;
  counterReady.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  counterReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                       1, &counterReady, 1, &headReady);
}

void OitManager::prepareResolve(VkCommandBuffer cmd,
                                const OitFrameResources& resources) const {
  if (cmd == VK_NULL_HANDLE ||
      resources.headPointerImage == VK_NULL_HANDLE ||
      resources.nodeBuffer == VK_NULL_HANDLE ||
      resources.counterBuffer == VK_NULL_HANDLE) {
    return;
  }

  constexpr VkPipelineStageFlags2 fragment =
      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
  constexpr VkAccessFlags2 shaderWrite = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
  constexpr VkAccessFlags2 shaderReadWrite =
      VK_ACCESS_2_SHADER_STORAGE_READ_BIT | shaderWrite;
  const VkImageMemoryBarrier2 headBarrier{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = fragment,
      .srcAccessMask = shaderWrite,
      .dstStageMask = fragment,
      .dstAccessMask = shaderReadWrite,
      .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = resources.headPointerImage,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  const std::array<VkBufferMemoryBarrier2, 2> bufferBarriers{{
      {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
       .srcStageMask = fragment,
       .srcAccessMask = shaderWrite,
       .dstStageMask = fragment,
       .dstAccessMask = shaderReadWrite,
       .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
       .buffer = resources.nodeBuffer,
       .size = VK_WHOLE_SIZE},
      makeOitCounterReadBarrier(resources.counterBuffer)}};
  const VkDependencyInfo dependency{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .bufferMemoryBarrierCount = static_cast<uint32_t>(bufferBarriers.size()),
      .pBufferMemoryBarriers = bufferBarriers.data(),
      .imageMemoryBarrierCount = 1,
      .pImageMemoryBarriers = &headBarrier};
  vkCmdPipelineBarrier2(cmd, &dependency);
}

}  // namespace container::renderer
