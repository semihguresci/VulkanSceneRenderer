#include "Container/renderer/effects/GaussianSplatPass.h"
#include "Container/renderer/core/RenderDisplay.h"

#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderGraph.h"
#include "Container/renderer/deferred/DeferredRasterFrameState.h"
#include "Container/renderer/effects/NeuralCaptureExclusion.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/effects/ScreenReflectionPass.h"
#include "Container/renderer/resources/FrameResourceRegistry.h"
#include "Container/renderer/resources/FrameResourceManager.h"
#include "Container/renderer/scene/SceneViewport.h"
#include "Container/scene/GaussianSplatLayout.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FileLoader.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/VulkanDevice.h"
#include "Container/utility/VulkanMemoryManager.h"
#include "Container/utility/ShaderModule.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace container::renderer {
namespace {

constexpr auto kDrawStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr auto kReadOnlyDepth = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
// Match the Gaussian OIT flags in oit_common.slang.
constexpr uint32_t kSrgbGaussianOitFlag = 1u << 11u;
constexpr uint32_t kSiteGaussianOitFlag = 1u << 12u;

struct alignas(16) GpuGaussianSplat {
  glm::vec4 centerOpacity;
  glm::vec4 rotation;
  glm::vec4 scale;
};

struct alignas(16) GaussianDrawPushConstants {
  glm::mat4 worldFromField;
  VkDeviceAddress splats;
  VkDeviceAddress coefficients;
  uint32_t coefficientCount;
  uint32_t colorFlags;
  uint32_t boundedOitRows;
  uint32_t footprintFilter;
  VkDeviceAddress exclusions;
  uint32_t exclusionCount;
  uint32_t relightable{};
  glm::vec4 sectionPlane;
};

static_assert(sizeof(GpuGaussianSplat) == 48);
static_assert(offsetof(GaussianDrawPushConstants, splats) == 64);
static_assert(offsetof(GaussianDrawPushConstants, coefficients) == 72);
static_assert(offsetof(GaussianDrawPushConstants, coefficientCount) == 80);
static_assert(offsetof(GaussianDrawPushConstants, boundedOitRows) == 88);
static_assert(offsetof(GaussianDrawPushConstants, footprintFilter) == 92);
static_assert(offsetof(GaussianDrawPushConstants, exclusions) == 96);
static_assert(offsetof(GaussianDrawPushConstants, relightable) == 108);
static_assert(offsetof(GaussianDrawPushConstants, sectionPlane) == 112);
static_assert(sizeof(GaussianDrawPushConstants) == 128);

struct GpuGaussianField {
  VkDeviceSize splatOffset{};
  VkDeviceSize coefficientOffset{};
  size_t count{};
  uint32_t coefficientCount{};
  uint32_t colorFlags{};
  bool relightable{};
};

VkDeviceAddress addressOf(VkDevice device, VkBuffer buffer) {
  const VkBufferDeviceAddressInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
  return vkGetBufferDeviceAddress(device, &info);
}

struct ShaderModule {
  VkDevice device{};
  VkShaderModule handle{};

  ShaderModule(VkDevice device, const std::filesystem::path& path)
      : device(device), handle(gpu::createShaderModule(device, container::util::readFile(path))) {}
  ~ShaderModule() { destroyOwnedShaderModule(device, handle, nullptr); }
  ShaderModule(const ShaderModule&) = delete;
  ShaderModule& operator=(const ShaderModule&) = delete;
};

VkImageView depthForGather(const FrameRecordParams& frame, bool multisampled) {
  const auto technique = frame.runtime.activeTechnique;
  if (!multisampled) {
    const auto* depth = frame.imageBinding(technique, "depth-sampling-view");
    return depth ? depth->view : VK_NULL_HANDLE;
  }

  const auto* target = frame.framebufferBinding(technique, technique == RenderTechniqueId::ForwardRaster
      ? "lighting-framebuffer" : "lighting-framebuffer-msaa");
  if (!target || !target->renderPass || !target->framebuffer ||
      target->renderPass->depth.attachment >= target->framebuffer->attachments.size())
    return VK_NULL_HANDLE;
  return target->framebuffer->attachments[target->renderPass->depth.attachment];
}

} // namespace

struct GaussianSplatGpuGeneration {
  gpu::AllocationManager* allocator{};
  std::shared_ptr<const scene::GaussianSplatAsset> source;
  gpu::AllocatedBuffer splats;
  gpu::AllocatedBuffer coefficients;
  VkDeviceAddress splatAddress{};
  VkDeviceAddress coefficientAddress{};
  std::vector<GpuGaussianField> fields;

  explicit GaussianSplatGpuGeneration(gpu::AllocationManager& allocator) : allocator(&allocator) {}
  ~GaussianSplatGpuGeneration() {
    allocator->destroyBuffer(coefficients);
    allocator->destroyBuffer(splats);
  }
  [[nodiscard]] VkDeviceSize bytes() const noexcept {
    return splats.allocation_info.size + coefficients.allocation_info.size;
  }
};

namespace {

uint32_t boundedOitRows(const FrameRecordParams& frame, bool multisampled) {
  const auto technique = frame.runtime.activeTechnique;
  const auto* nodes = frame.bufferBinding(technique, "oit-node-buffer");
  if (!nodes || nodes->size / sizeof(OitNode) < kOitCounterStripeCount)
    return 0;

  uint32_t samples = 1;
  if (multisampled) {
    const auto* color = frame.imageBinding(technique, "scene-color-msaa");
    if (!color)
      return 0;
    samples = color->samples;
  }
  uint64_t splats = 0;
  for (const auto& batch : frame.gaussianSplats.batches) {
    for (const auto& instance : batch.instances) {
      const uint64_t count = batch.generation->fields[instance.fieldIndex].count;
      if (count > std::numeric_limits<uint32_t>::max() - splats)
        return 0;
      splats += count;
    }
  }
  const auto [width, height] = frame.runtime.sceneExtent;
  return scene::gaussianSplatOitRows(splats, width, height, samples, kOitCounterStripeCount);
}

} // namespace

struct GaussianSplatPass::Impl {
  struct Frame {
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    std::vector<PreparedAsset> retainedAssets;
    std::vector<NeuralCaptureGpuExclusionRegions::Regions> retainedExclusions;
  };

  std::shared_ptr<gpu::VulkanDevice> device;
  gpu::AllocationManager& allocator;
  gpu::PipelineManager& pipelines;
  VkDeviceSize bufferLimit{};
  VkDeviceSize allocationLimit{};
  uint32_t storageRange{};
  VkPipelineLayout layout{};
  VkDescriptorSetLayout clipLayout{};
  VkPipeline scalar{};
  VkPipeline multisample{};
  VkPipeline occlusion{};
  PreparedAsset active;
  std::vector<Frame> frames;

  VkDescriptorSet clipDescriptor(Frame& frame, VkBuffer clip) {
    const auto vk = device->device();
    if (!frame.set) {
      frame.pool = pipelines.createDescriptorPool({{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}}, 1);
      const VkDescriptorSetAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
          .descriptorPool = frame.pool, .descriptorSetCount = 1, .pSetLayouts = &clipLayout};
      if (vkAllocateDescriptorSets(vk, &alloc, &frame.set) != VK_SUCCESS) {
        pipelines.destroyDescriptorPool(frame.pool);
        throw std::runtime_error("Could not allocate Gaussian scene clip descriptors.");
      }
    }
    const VkDescriptorBufferInfo buffer{.buffer = clip, .range = sizeof(gpu::SceneClipState)};
    const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.set,
        .dstBinding = 6, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &buffer};
    vkUpdateDescriptorSets(vk, 1, &write, 0, nullptr);
    return frame.set;
  }

  VkPipeline createPipeline(const std::filesystem::path& directory, RenderingPassHandle lighting,
                            VkPipelineLayout candidateLayout, bool sampleShading, bool depthTest = true) {
    const auto suffix = sampleShading ? "_msaa" : "";
    const ShaderModule vertex(device->device(), directory / ("gaussian_splats" + std::string(suffix) + ".vert.spv"));
    const ShaderModule fragment(device->device(), directory / ("gaussian_splats" + std::string(suffix) + ".frag.spv"));
    const std::array stages{
        VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex.handle, .pName = "vertMain"},
        VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment.handle, .pName = "fragMain"}};
    const VkPipelineVertexInputStateCreateInfo vertexInput{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    const VkPipelineViewportStateCreateInfo viewport{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo raster{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.f};
    const VkPipelineMultisampleStateCreateInfo samples{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = lighting->samples, .sampleShadingEnable = sampleShading ? VK_TRUE : VK_FALSE,
        .minSampleShading = 1.f};
    const VkPipelineDepthStencilStateCreateInfo depth{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = depthTest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = VK_FALSE, .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL};
    const VkPipelineColorBlendStateCreateInfo blend{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    const std::array dynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<uint32_t>(dynamicStates.size()), .pDynamicStates = dynamicStates.data()};
    gpu::RenderingPass depthPass;
    depthPass.depthFormat = lighting->depthFormat;
    depthPass.samples = lighting->samples;
    RenderingGraphicsPipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.stageCount = static_cast<uint32_t>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = candidateLayout;
    info.renderPass = &depthPass;
    return pipelines.createGraphicsPipeline(info, "gaussian-splats" + std::string(depthTest ? suffix : "_occlusion"));
  }
};

GaussianSplatPass::GaussianSplatPass(std::shared_ptr<gpu::VulkanDevice> device,
                                  gpu::AllocationManager& allocator, gpu::PipelineManager& pipelines)
    : impl_(new Impl{std::move(device), allocator, pipelines}) {
  VkPhysicalDeviceMaintenance4Properties buffers{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
  VkPhysicalDeviceMaintenance3Properties memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
  memory.pNext = &buffers;
  VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  properties.pNext = &memory;
  vkGetPhysicalDeviceProperties2(impl_->device->physicalDevice(), &properties);
  impl_->allocationLimit = memory.maxMemoryAllocationSize;
  impl_->bufferLimit = std::min(buffers.maxBufferSize, impl_->allocationLimit);
  impl_->storageRange = properties.properties.limits.maxStorageBufferRange;
}

GaussianSplatPass::~GaussianSplatPass() { releasePipelines(); }

void GaussianSplatPass::releasePipelines() noexcept {
  auto& state = *impl_;
  state.pipelines.destroyPipeline(state.scalar);
  state.pipelines.destroyPipeline(state.multisample);
  state.pipelines.destroyPipeline(state.occlusion);
  state.pipelines.destroyPipelineLayout(state.layout);
  for (auto& frame : state.frames) state.pipelines.destroyDescriptorPool(frame.pool);
  state.frames.clear();
  state.pipelines.destroyDescriptorSetLayout(state.clipLayout);
}

void GaussianSplatPass::createPipelines(const std::filesystem::path& shaderRoot,
                                       VkDescriptorSetLayout frameLightingLayout, VkDescriptorSetLayout oitLayout,
                                       VkDescriptorSetLayout lightLayout,
                                       RenderingPassHandle scalarLightingPass,
                                       RenderingPassHandle forwardMsaaLightingPass,
                                       RenderingPassHandle deferredMsaaLightingPass) {
  if (!scalarLightingPass || !frameLightingLayout || !oitLayout || !lightLayout)
    return;
  auto& state = *impl_;
  VkPipelineLayout layout{};
  VkDescriptorSetLayout clipLayout{};
  VkPipeline scalar{}, multisample{}, occlusion{};
  try {
    const auto shaders = shaderRoot / "spv_shaders";
    clipLayout = state.pipelines.createDescriptorSetLayout({
        {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}}, {0});
    layout = state.pipelines.createPipelineLayout({frameLightingLayout, oitLayout, clipLayout, lightLayout},
                                                 {{kDrawStages, 0, sizeof(GaussianDrawPushConstants)}});
    scalar = state.createPipeline(shaders, scalarLightingPass, layout, false);
    occlusion = state.createPipeline(shaders, scalarLightingPass, layout, false, false);
    const auto msaaPass = forwardMsaaLightingPass ? forwardMsaaLightingPass : deferredMsaaLightingPass;
    if (msaaPass && msaaPass->samples != VK_SAMPLE_COUNT_1_BIT && state.device->enabledFeatures().sampleRateShading)
      multisample = state.createPipeline(shaders, msaaPass, layout, true);
  } catch (...) {
    state.pipelines.destroyPipeline(multisample);
    state.pipelines.destroyPipeline(scalar);
    state.pipelines.destroyPipeline(occlusion);
    state.pipelines.destroyPipelineLayout(layout);
    state.pipelines.destroyDescriptorSetLayout(clipLayout);
    throw;
  }
  releasePipelines();
  state.layout = layout;
  state.clipLayout = clipLayout;
  state.scalar = scalar;
  state.multisample = multisample;
  state.occlusion = occlusion;
}

GaussianSplatPass::PreparedAsset GaussianSplatPass::prepareAsset(std::shared_ptr<const scene::GaussianSplatAsset> asset,
    bool retainSource, VkDeviceSize maxAllocationBytes) {
  if (!asset || asset->fields.empty())
    return {};
  auto& state = *impl_;
  if (retainSource && state.active && state.active->source == asset) {
    if (state.active->bytes() > maxAllocationBytes)
      throw std::runtime_error("Gaussian tile buffers exceed the reserved device allocation");
    return state.active;
  }
  if (asset->fields.size() > std::numeric_limits<uint32_t>::max())
    throw std::invalid_argument("Gaussian field indices exceed the renderer index range");

  auto generation = std::make_shared<GaussianSplatGpuGeneration>(state.allocator);
  if (retainSource) generation->source = asset;
  generation->fields.reserve(asset->fields.size());
  scene::GaussianSplatBufferLayout layout;
  static_assert(sizeof(GpuGaussianSplat) == scene::GaussianSplatBufferLayout::splatStride);
  for (const auto& field : asset->fields) {
    const size_t count = field.splats.size();
    const uint32_t coefficients = field.coefficientCount;
    const bool relightable = !field.materials.empty();
    const auto offsets = layout;
    layout.append(count, coefficients, relightable, state.bufferLimit);
    if (field.coefficients.size() != count * coefficients || (relightable && field.materials.size() != count))
      throw std::invalid_argument("Invalid Gaussian splat field, spherical harmonic count, or material count");
    if (scene::gaussianSplatDrawCapacity(coefficients, relightable, state.storageRange) == 0)
      throw std::runtime_error("Gaussian splat exceeds the device storage range");
    const auto flags = !relightable && field.colorSpace == scene::GaussianSplatColorSpace::Srgb
        ? kSrgbGaussianOitFlag : 0u;
    generation->fields.push_back({.splatOffset = offsets.splatBytes, .coefficientOffset = offsets.appearanceBytes,
        .count = count, .coefficientCount = coefficients, .colorFlags = flags, .relightable = relightable});
  }
  if (layout.splatBytes == 0)
    return {};
  constexpr auto usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
  const auto* memory = state.allocator.memoryManager();
  const auto allocationBytes = [&](VkDeviceSize bytes) {
    const auto resident = memory->bufferAllocationBytes(bytes, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto staging = memory->bufferAllocationBytes(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (resident > state.allocationLimit || staging > state.allocationLimit)
      throw std::runtime_error("Gaussian splat upload exceeds the Vulkan memory allocation limit");
    return resident;
  };
  const auto splatBytes = allocationBytes(layout.splatBytes);
  const auto coefficientBytes = allocationBytes(layout.appearanceBytes);
  if (splatBytes > maxAllocationBytes || coefficientBytes > maxAllocationBytes - splatBytes)
    throw std::runtime_error("Gaussian tile buffers exceed the reserved device allocation");

  // Release the host copy of the first buffer before packing the second.
  {
    std::vector<GpuGaussianSplat> packedSplats;
    packedSplats.reserve(layout.splatBytes / sizeof(GpuGaussianSplat));
    for (const auto& field : asset->fields) {
      for (const auto& splat : field.splats) {
        const auto q = splat.rotation;
        packedSplats.push_back({glm::vec4(splat.position, splat.opacity), glm::vec4(q.x, q.y, q.z, q.w),
                                glm::vec4(splat.scale, 0.f)});
      }
    }
    generation->splats = state.allocator.uploadBuffer(std::as_bytes(std::span(packedSplats)), usage);
  }
  std::vector<float> packedCoefficients;
  packedCoefficients.reserve(layout.appearanceBytes / sizeof(float));
  for (const auto& field : asset->fields) {
    const bool relightable = !field.materials.empty();
    for (size_t index = 0; index < field.splats.size(); ++index) {
      const auto coefficients = std::span(field.coefficients).subspan(index * field.coefficientCount,
                                                                      field.coefficientCount);
      for (const auto& coefficient : coefficients)
        packedCoefficients.insert(packedCoefficients.end(), {coefficient.x, coefficient.y, coefficient.z});
      if (relightable) {
        const auto& material = field.materials[index];
        packedCoefficients.insert(packedCoefficients.end(), {material.normal.x, material.normal.y, material.normal.z,
            material.roughness, material.albedo.x, material.albedo.y, material.albedo.z, material.metallic});
      }
    }
  }
  generation->coefficients = state.allocator.uploadBuffer(std::as_bytes(std::span(packedCoefficients)), usage);
  generation->splatAddress = addressOf(state.device->device(), generation->splats.buffer);
  generation->coefficientAddress = addressOf(state.device->device(), generation->coefficients.buffer);
  if (!generation->splatAddress || !generation->coefficientAddress)
    throw std::runtime_error("Device address unavailable for Gaussian splat buffers");
  return generation;
}

void GaussianSplatPass::publishAsset(PreparedAsset asset) noexcept { impl_->active = std::move(asset); }

VkDeviceSize GaussianSplatPass::assetAllocationBytes(const PreparedAsset& asset) noexcept {
  return asset ? asset->bytes() : 0;
}

void GaussianSplatPass::setAsset(std::shared_ptr<const scene::GaussianSplatAsset> asset) {
  publishAsset(prepareAsset(std::move(asset)));
}

FrameGaussianSplatState GaussianSplatPass::captureFrame(
    uint32_t imageIndex, std::span<const GaussianSplatInstance> instances,
    std::span<const GaussianSplatLayerDraw> siteLayers, VkBuffer sceneClipBuffer) {
  auto& state = *impl_;
  if (imageIndex >= state.frames.size())
    state.frames.resize(static_cast<size_t>(imageIndex) + 1);
  FrameGaussianSplatState result{.sceneClipBuffer = sceneClipBuffer};
  if (state.active && !instances.empty()) {
    GaussianSplatDrawBatch batch{.generation = state.active};
    batch.instances.reserve(instances.size());
    for (const auto& instance : instances)
      if (instance.fieldIndex < state.active->fields.size() && state.active->fields[instance.fieldIndex].count)
        batch.instances.push_back(instance);
    if (!batch.instances.empty()) result.batches.push_back(std::move(batch));
  }
  for (const auto& layer : siteLayers) {
    if (!layer.generation) continue;
    GaussianSplatDrawBatch batch{.generation = layer.generation, .exclusions = layer.exclusions, .siteCapture = true};
    if (layer.localInstances) {
      batch.instances.reserve(layer.localInstances->size());
      for (auto instance : *layer.localInstances) {
        if (instance.fieldIndex >= batch.generation->fields.size() ||
            !batch.generation->fields[instance.fieldIndex].count) continue;
        instance.world = layer.world * instance.world;
        batch.instances.push_back(instance);
      }
    } else {
      for (uint32_t field = 0; field < batch.generation->fields.size(); ++field)
        if (batch.generation->fields[field].count)
          batch.instances.push_back({.fieldIndex = field, .world = layer.world});
    }
    if (!batch.instances.empty()) result.batches.push_back(std::move(batch));
  }
  auto& retained = state.frames[imageIndex];
  retained.retainedAssets.clear();
  retained.retainedExclusions.clear();
  for (const auto& batch : result.batches) {
    retained.retainedAssets.push_back(batch.generation);
    if (batch.exclusions) retained.retainedExclusions.push_back(batch.exclusions);
  }
  return result;
}

VkDeviceSize GaussianSplatPass::allocationBytes() const noexcept {
  const auto& state = *impl_;
  VkDeviceSize bytes = state.active ? state.active->bytes() : 0;
  for (auto frame = state.frames.begin(); frame != state.frames.end(); ++frame) {
    const auto& retained = frame->retainedAssets;
    for (auto asset = retained.begin(); asset != retained.end(); ++asset) {
      if (*asset == state.active || std::find(retained.begin(), asset, *asset) != asset)
        continue;
      const bool alreadyCounted = std::any_of(state.frames.begin(), frame, [&](const auto& prior) {
        return std::ranges::find(prior.retainedAssets, *asset) != prior.retainedAssets.end();
      });
      if (!alreadyCounted) bytes += (*asset)->bytes();
    }
  }
  return bytes;
}

bool GaussianSplatPass::ready(const FrameRecordParams& frame) const {
  const bool multisampled = usesMultisampleOit(frame);
  const auto technique = frame.runtime.activeTechnique;
  return frame.gaussianSplats.hasDraws() && frame.gaussianSplats.sceneClipBuffer && rasterFrameAllowsOit(frame) &&
      !capturesRawScreenReflectionDiagnostic(frame) &&
      (multisampled ? impl_->multisample : impl_->scalar) && depthForGather(frame, multisampled) &&
      frame.descriptorSet(technique, "frame-lighting-descriptor-set") &&
      frame.descriptorSet(technique, "light-descriptor-set") &&
      frame.descriptorSet(technique, "oit-descriptor-set");
}

bool GaussianSplatPass::supportsMultisampleGather() const noexcept {
  return impl_->multisample != VK_NULL_HANDLE;
}

void GaussianSplatPass::record(VkCommandBuffer command, const FrameRecordParams& frame) const {
  auto& state = *impl_;
  const bool multisampled = usesMultisampleOit(frame);
  const bool inspectOcclusion = frame.debug.displayMode == static_cast<uint32_t>(GBufferViewMode::CaptureOcclusion);
  const auto technique = frame.runtime.activeTechnique;
  const auto clipSet = state.clipDescriptor(state.frames[frame.runtime.imageIndex], frame.gaussianSplats.sceneClipBuffer);
  const auto fastRows = boundedOitRows(frame, multisampled);
  const VkExtent2D extent = frame.runtime.sceneExtent;
  const VkMemoryBarrier2 oitBarrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
  const VkDependencyInfo sync{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1, .pMemoryBarriers = &oitBarrier};
  vkCmdPipelineBarrier2(command, &sync);

  const VkRenderingAttachmentInfo depth{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = depthForGather(frame, multisampled), .imageLayout = kReadOnlyDepth,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_NONE};
  const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, extent}, .layerCount = 1, .pDepthAttachment = &depth};
  vkCmdBeginRendering(command, &rendering);
  recordSceneViewportAndScissor(command, extent);
  const VkPipeline standardPipeline = multisampled ? state.multisample : state.scalar;
  VkPipeline activePipeline = VK_NULL_HANDLE;
  const std::array sets{frame.descriptorSet(technique, "frame-lighting-descriptor-set"),
                        frame.descriptorSet(technique, "oit-descriptor-set"), clipSet,
                        frame.descriptorSet(technique, "light-descriptor-set")};
  vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, state.layout, 0,
                          static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);
  const auto* clip = frame.pushConstants.bindless;
  const glm::vec4 sectionPlane = clip && clip->sectionPlaneEnabled ? clip->sectionPlane : glm::vec4(0.0f);
  for (const auto& batch : frame.gaussianSplats.batches) {
    const VkPipeline pipeline = inspectOcclusion && batch.siteCapture ? state.occlusion : standardPipeline;
    if (pipeline != activePipeline) {
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      activePipeline = pipeline;
    }
    const auto& generation = *batch.generation;
    for (const auto& instance : batch.instances) {
      const auto& field = generation.fields[instance.fieldIndex];
      GaussianDrawPushConstants push{.worldFromField = instance.world,
          .splats = generation.splatAddress + field.splatOffset,
          .coefficients = generation.coefficientAddress + field.coefficientOffset,
          .coefficientCount = field.coefficientCount,
          .colorFlags = field.colorFlags | (batch.siteCapture ? kSiteGaussianOitFlag : 0u),
          .boundedOitRows = fastRows,
          .footprintFilter = static_cast<uint32_t>(frame.gaussianSplats.footprintFilter),
          .exclusions = batch.exclusions ? batch.exclusions->address() : 0,
          .exclusionCount = batch.exclusions ? batch.exclusions->count() : 0,
          .relightable = field.relightable ? 1u : 0u,
          .sectionPlane = sectionPlane};
      const auto capacity = scene::gaussianSplatDrawCapacity(
          field.coefficientCount, field.relightable, state.storageRange);
      const auto stride = scene::gaussianSplatGpuBytesPerPoint(field.coefficientCount, field.relightable);
      for (auto remaining = field.count; remaining != 0;) {
        const auto count = static_cast<uint32_t>(std::min<size_t>(remaining, capacity));
        vkCmdPushConstants(command, state.layout, kDrawStages, 0, sizeof(push), &push);
        vkCmdDraw(command, 4, count, 0, 0);
        remaining -= count;
        push.splats += count * sizeof(GpuGaussianSplat);
        push.coefficients += count * (stride - sizeof(GpuGaussianSplat));
      }
    }
  }
  vkCmdEndRendering(command);
}

void registerGaussianSplatPass(RenderGraphBuilder& graph) {
  graph.addPass(RenderPassId::GaussianSplats,
                {RenderPassId::OitClear, RenderPassId::Lighting, RenderPassId::BimReflectionDisplayOverlays},
                [](VkCommandBuffer command, const FrameRecordParams& frame) {
                  frame.services.gaussianSplatPass->record(command, frame);
                });
  graph.setPassReadiness(RenderPassId::GaussianSplats, [](const FrameRecordParams& frame) {
    const auto* pass = frame.services.gaussianSplatPass;
    return pass && pass->ready(frame) ? renderPassReady() : renderPassNotNeeded();
  });
  // Capture diagnostics gather opacity with shadow-map generation disabled.
  // Keep the atlas ordered when available without requiring a writer in every view.
  graph.setPassResourceAccess(RenderPassId::GaussianSplats,
                              {RenderResourceId::SceneDepth, RenderResourceId::OitStorage,
                               RenderResourceId::LightingData, RenderResourceId::EnvironmentMaps,
                               RenderResourceId::ShadowData}, {RenderResourceId::ShadowAtlas},
                              {RenderResourceId::OitStorage});
}

} // namespace container::renderer
