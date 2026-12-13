#include "Container/renderer/effects/RadianceFieldPass.h"
#include "Container/renderer/core/RenderDisplay.h"

#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderGraph.h"
#include "Container/renderer/deferred/DeferredRasterFrameState.h"
#include "Container/renderer/effects/NeuralCaptureExclusion.h"
#include "Container/renderer/effects/ScreenReflectionPass.h"
#include "Container/renderer/resources/FrameResourceRegistry.h"
#include "Container/renderer/scene/SceneViewport.h"
#include "Container/scene/RadianceFieldAsset.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FileLoader.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/ShaderModule.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <glm/gtc/type_ptr.hpp>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

constexpr auto kReadOnlyDepth = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
constexpr uint32_t kCoefficientCountShift = 8, kExclusionCountShift = 16;
constexpr uint32_t kInspectOpaqueOcclusion = 1u << 2;

struct alignas(16) RadianceFieldConstants {
  glm::mat4 gridFromWorld{1.0f};
  VkDeviceAddress samples{}, exclusions{};
  glm::uvec4 dimensions{};
  glm::vec3 trainingExtent{};
  uint32_t flags{};
  glm::vec4 sectionPlane{};
};
static_assert(sizeof(RadianceFieldConstants) == 128);
static_assert(offsetof(RadianceFieldConstants, samples) == 64);
static_assert(offsetof(RadianceFieldConstants, exclusions) == 72);
static_assert(offsetof(RadianceFieldConstants, dimensions) == 80);
static_assert(offsetof(RadianceFieldConstants, trainingExtent) == 96);
static_assert(offsetof(RadianceFieldConstants, flags) == 108);
static_assert(offsetof(RadianceFieldConstants, sectionPlane) == 112);

struct ShaderModule {
  VkDevice device{};
  VkShaderModule handle{};

  ShaderModule(VkDevice device, const std::filesystem::path& path)
      : device(device), handle(gpu::createShaderModule(device, util::readFile(path))) {}
  ~ShaderModule() { destroyOwnedShaderModule(device, handle, nullptr); }
  ShaderModule(const ShaderModule&) = delete;
  ShaderModule& operator=(const ShaderModule&) = delete;
};

VkPipeline CreateGraphicsPipeline(gpu::VulkanDevice& device, gpu::PipelineManager& pipelines,
                                  const std::filesystem::path& shaders, VkPipelineLayout layout) {
  const ShaderModule vertex(device.device(), shaders / "radiance_field.vert.spv");
  const ShaderModule fragment(device.device(), shaders / "radiance_field.frag.spv");
  const std::array stages{
      VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex.handle, .pName = "vertMain"},
      VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment.handle, .pName = "fragMain"}};
  const VkPipelineVertexInputStateCreateInfo vertices{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  const VkPipelineInputAssemblyStateCreateInfo assembly{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  const VkPipelineViewportStateCreateInfo viewport{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
  const VkPipelineRasterizationStateCreateInfo raster{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
  const VkPipelineMultisampleStateCreateInfo multisample{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
  const VkPipelineColorBlendStateCreateInfo blend{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  const std::array dynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  const VkPipelineDynamicStateCreateInfo dynamic{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = static_cast<uint32_t>(dynamicStates.size()), .pDynamicStates = dynamicStates.data()};
  gpu::RenderingPass storageOnly{};
  RenderingGraphicsPipelineCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  info.stageCount = static_cast<uint32_t>(stages.size());
  info.pStages = stages.data();
  info.pVertexInputState = &vertices;
  info.pInputAssemblyState = &assembly;
  info.pViewportState = &viewport;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &multisample;
  info.pColorBlendState = &blend;
  info.pDynamicState = &dynamic;
  info.layout = layout;
  info.renderPass = &storageOnly;
  return pipelines.createGraphicsPipeline(info, "radiance-field");
}

bool MatrixFitsFloat(const glm::dmat4& matrix) {
  return std::all_of(glm::value_ptr(matrix), glm::value_ptr(matrix) + 16,
      [](double value) { return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max(); });
}

} // namespace

struct RadianceFieldGpuGeneration {
  gpu::AllocationManager& allocator;
  gpu::AllocatedBuffer samples;
  VkDeviceAddress address{};
  glm::dmat4 gridFromTraining{1.0};
  glm::vec3 trainingExtent{};
  glm::uvec4 dimensions{};
  uint32_t coefficientCount{};

  explicit RadianceFieldGpuGeneration(gpu::AllocationManager& allocator) : allocator(allocator) {}
  ~RadianceFieldGpuGeneration() { allocator.destroyBuffer(samples); }
};

struct RadianceFieldPass::Impl {
  struct Frame {
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    std::vector<PreparedAsset> retained;
    std::vector<NeuralCaptureGpuExclusionRegions::Regions> retainedExclusions;
  };

  std::shared_ptr<gpu::VulkanDevice> device;
  gpu::AllocationManager& allocator;
  gpu::PipelineManager& pipelines;
  VkDescriptorSetLayout fieldLayout{};
  VkPipelineLayout layout{};
  VkPipeline pipeline{};
  std::vector<Frame> frames;

  VkDescriptorSet descriptors(Frame& frame, VkImageView depth, VkBuffer clip) {
    const auto vk = device->device();
    if (!frame.set) {
      frame.pool = pipelines.createDescriptorPool({{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
                                                   {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}}, 1);
      const VkDescriptorSetAllocateInfo alloc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
          .descriptorPool = frame.pool, .descriptorSetCount = 1, .pSetLayouts = &fieldLayout};
      if (vkAllocateDescriptorSets(vk, &alloc, &frame.set) != VK_SUCCESS) {
        pipelines.destroyDescriptorPool(frame.pool);
        throw std::runtime_error("Could not allocate radiance field frame descriptors.");
      }
    }
    const VkDescriptorImageInfo image{.imageView = depth, .imageLayout = kReadOnlyDepth};
    const VkDescriptorBufferInfo buffer{.buffer = clip, .range = sizeof(gpu::SceneClipState)};
    const std::array writes{
        VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.set,
            .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .pImageInfo = &image},
        VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = frame.set,
            .dstBinding = 6, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &buffer}};
    vkUpdateDescriptorSets(vk, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    return frame.set;
  }
};

RadianceFieldPass::RadianceFieldPass(std::shared_ptr<gpu::VulkanDevice> device, gpu::AllocationManager& allocator,
                                      gpu::PipelineManager& pipelines)
    : impl_(new Impl{std::move(device), allocator, pipelines}) {}

RadianceFieldPass::~RadianceFieldPass() { releasePipelines(); }

void RadianceFieldPass::releasePipelines() noexcept {
  auto& state = *impl_;
  for (auto& frame : state.frames) state.pipelines.destroyDescriptorPool(frame.pool);
  state.frames.clear();
  state.pipelines.destroyPipeline(state.pipeline);
  state.pipelines.destroyPipelineLayout(state.layout);
  state.pipelines.destroyDescriptorSetLayout(state.fieldLayout);
}

void RadianceFieldPass::createPipelines(const std::filesystem::path& shaderRoot,
                                       VkDescriptorSetLayout frameLightingLayout, VkDescriptorSetLayout oitLayout) {
  if (!frameLightingLayout || !oitLayout) return;
  auto& state = *impl_;
  VkDescriptorSetLayout fieldLayout{};
  VkPipelineLayout layout{};
  VkPipeline pipeline{};
  try {
    fieldLayout = state.pipelines.createDescriptorSetLayout({
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}}, {0, 0});
    layout = state.pipelines.createPipelineLayout({frameLightingLayout, oitLayout, fieldLayout},
        {{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(RadianceFieldConstants)}});
    pipeline = CreateGraphicsPipeline(*state.device, state.pipelines, shaderRoot / "spv_shaders", layout);
  } catch (...) {
    state.pipelines.destroyPipeline(pipeline);
    state.pipelines.destroyPipelineLayout(layout);
    state.pipelines.destroyDescriptorSetLayout(fieldLayout);
    throw;
  }
  releasePipelines();
  state.fieldLayout = fieldLayout;
  state.layout = layout;
  state.pipeline = pipeline;
}

RadianceFieldPass::PreparedAsset RadianceFieldPass::prepareAsset(std::shared_ptr<const scene::RadianceFieldAsset> asset) {
  if (!asset || asset->shDegree > scene::kMaxRadianceFieldShDegree)
    throw std::invalid_argument("Invalid radiance field asset or spherical harmonic degree.");
  size_t elements = asset->sampleStride();
  auto& state = *impl_;
  auto generation = std::make_shared<RadianceFieldGpuGeneration>(state.allocator);
  for (int axis = 0; axis < 3; ++axis) {
    const auto dimension = asset->dimensions[axis];
    if (dimension < 2 || dimension > scene::kMaxRadianceFieldGridEdge)
      throw std::invalid_argument("Invalid radiance field grid dimension.");
    elements *= dimension;
    generation->dimensions[axis] = dimension;
    const double extent = asset->trainingBoundsMax[axis] - asset->trainingBoundsMin[axis];
    if (!std::isfinite(extent) || extent <= 0.0 || extent > std::numeric_limits<float>::max() ||
        static_cast<float>(extent) <= 0.0f)
      throw std::invalid_argument("Radiance field bounds exceed the viewport numeric range.");
    generation->trainingExtent[axis] = static_cast<float>(extent);
    generation->gridFromTraining[axis][axis] = 1.0 / extent;
    generation->gridFromTraining[3][axis] = -asset->trainingBoundsMin[axis] / extent;
  }
  generation->dimensions.w = scene::kMaxRadianceFieldMarchSteps;
  if (elements != asset->samples.size() || elements > scene::kMaxRadianceFieldPayloadBytes / sizeof(float))
    throw std::invalid_argument("Invalid radiance field GPU payload size.");
  generation->samples = state.allocator.uploadBuffer(std::as_bytes(std::span(asset->samples)),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
  const VkBufferDeviceAddressInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
      .buffer = generation->samples.buffer};
  generation->address = vkGetBufferDeviceAddress(state.device->device(), &info);
  if (!generation->address) throw std::runtime_error("Radiance field GPU buffer has no device address.");
  generation->coefficientCount = asset->coefficientCount();
  return generation;
}

FrameRadianceFieldState RadianceFieldPass::captureFrame(uint32_t imageIndex,
    std::span<const RadianceFieldLayerDraw> layers, VkBuffer sceneClipBuffer) {
  auto& frames = impl_->frames;
  if (imageIndex >= frames.size()) frames.resize(static_cast<size_t>(imageIndex) + 1);
  auto& retained = frames[imageIndex].retained;
  auto& retainedExclusions = frames[imageIndex].retainedExclusions;
  retained.clear();
  retainedExclusions.clear();
  FrameRadianceFieldState frame{.sceneClipBuffer = sceneClipBuffer};
  frame.layers.reserve(layers.size());
  for (const auto& layer : layers) {
    if (!layer.generation) continue;
    frame.layers.push_back(layer);
    retained.push_back(layer.generation);
    if (layer.exclusions) retainedExclusions.push_back(layer.exclusions);
  }
  return frame;
}

void RadianceFieldPass::validatePlacement(const RadianceFieldLayerDraw& layer) const {
  if (!layer.generation) throw std::invalid_argument("Missing radiance field GPU payload.");
  const auto gridFromWorld = layer.generation->gridFromTraining * glm::inverse(layer.worldFromTraining);
  if (!MatrixFitsFloat(gridFromWorld))
    throw std::invalid_argument("Radiance field placement exceeds the viewport numeric range.");
}

VkDeviceSize RadianceFieldPass::allocationBytes() const noexcept {
  VkDeviceSize total = 0;
  const auto& frames = impl_->frames;
  for (auto frame = frames.begin(); frame != frames.end(); ++frame) {
    const auto& retained = frame->retained;
    for (auto asset = retained.begin(); asset != retained.end(); ++asset) {
      if (std::find(retained.begin(), asset, *asset) != asset) continue;
      const bool counted = std::any_of(frames.begin(), frame, [&](const auto& prior) {
        return std::ranges::find(prior.retained, *asset) != prior.retained.end();
      });
      if (!counted) total += (*asset)->samples.allocation_info.size;
    }
  }
  return total;
}

bool RadianceFieldPass::ready(const FrameRecordParams& frame) const {
  const auto technique = frame.runtime.activeTechnique;
  const auto* depth = frame.imageBinding(technique, "depth-sampling-view");
  return impl_->pipeline && frame.radianceFields.hasDraws() && frame.radianceFields.sceneClipBuffer &&
      rasterFrameAllowsOit(frame) && !capturesRawScreenReflectionDiagnostic(frame) &&
      depth && depth->view && depth->samples == VK_SAMPLE_COUNT_1_BIT &&
      (depth->usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
      frame.descriptorSet(technique, "frame-lighting-descriptor-set") &&
      frame.descriptorSet(technique, "oit-descriptor-set");
}

void RadianceFieldPass::record(VkCommandBuffer command, const FrameRecordParams& frame) {
  auto& state = *impl_;
  const auto technique = frame.runtime.activeTechnique;
  const VkExtent2D extent = frame.runtime.sceneExtent;
  const auto depth = frame.imageBinding(technique, "depth-sampling-view")->view;
  const auto descriptors = state.descriptors(state.frames[frame.runtime.imageIndex], depth,
                                             frame.radianceFields.sceneClipBuffer);
  const VkMemoryBarrier2 memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
      .srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                       VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                       VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
  const VkDependencyInfo sync{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
  const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, extent}, .layerCount = 1};
  recordSceneViewportAndScissor(command, extent);
  vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, state.pipeline);
  const std::array sets{frame.descriptorSet(technique, "frame-lighting-descriptor-set"),
                        frame.descriptorSet(technique, "oit-descriptor-set"), descriptors};
  vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, state.layout, 0,
                          static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);
  const auto* clip = frame.pushConstants.bindless;
  const bool inspectOcclusion = frame.debug.displayMode == static_cast<uint32_t>(GBufferViewMode::CaptureOcclusion);
  const uint32_t flags = (frame.camera.orthographic ? 1u : 0u) | (clip && clip->sectionPlaneEnabled ? 2u : 0u) |
                         (inspectOcclusion ? kInspectOpaqueOcclusion : 0u);
  for (const auto& layer : frame.radianceFields.layers) {
    // Finish the previous gather before any invocation reads that pixel's
    // linked list. The depth and OIT writes also need to be visible on entry.
    vkCmdPipelineBarrier2(command, &sync);
    vkCmdBeginRendering(command, &rendering);
    const auto& asset = *layer.generation;
    const uint32_t exclusionCount = layer.exclusions ? layer.exclusions->count() : 0u;
    const RadianceFieldConstants constants{
        .gridFromWorld = glm::mat4(asset.gridFromTraining * glm::inverse(layer.worldFromTraining)),
        .samples = asset.address, .exclusions = layer.exclusions ? layer.exclusions->address() : 0u,
        .dimensions = asset.dimensions, .trainingExtent = asset.trainingExtent,
        .flags = flags | (asset.coefficientCount << kCoefficientCountShift) |
                 (exclusionCount << kExclusionCountShift),
        .sectionPlane = clip ? clip->sectionPlane : glm::vec4(0.0f)};
    vkCmdPushConstants(command, state.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), &constants);
    vkCmdDraw(command, 3, 1, 0, 0);
    vkCmdEndRendering(command);
  }
}

void registerRadianceFieldPass(RenderGraphBuilder& graph) {
  graph.addPass(RenderPassId::RadianceFields,
                {RenderPassId::OitClear, RenderPassId::Lighting, RenderPassId::BimReflectionDisplayOverlays,
                 RenderPassId::GaussianSplats},
                [](VkCommandBuffer command, const FrameRecordParams& frame) {
                  frame.services.radianceFieldPass->record(command, frame);
                });
  graph.setPassReadiness(RenderPassId::RadianceFields, [](const FrameRecordParams& frame) {
    const auto* pass = frame.services.radianceFieldPass;
    return pass && pass->ready(frame) ? renderPassReady() : renderPassNotNeeded();
  });
  graph.setPassResourceAccess(RenderPassId::RadianceFields,
                              {RenderResourceId::CameraBuffer, RenderResourceId::SceneDepth,
                               RenderResourceId::OitStorage}, {},
                              {RenderResourceId::OitStorage});
}

} // namespace container::renderer
