#include "Container/renderer/effects/ScreenReflectionPass.h"

#include "Container/renderer/core/RendererMsaa.h"
#include "Container/renderer/deferred/DeferredRasterResourceBridge.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/forward/ForwardRasterLightingPassRecorder.h"
#include "Container/renderer/raytracing/RayShadowManager.h"
#include "Container/renderer/resources/FrameResourceManager.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/Logger.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace container::renderer {
namespace {
constexpr auto kColorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr auto kHistoryFormat = VK_FORMAT_R32G32B32A32_UINT;
constexpr auto kDepthIntervalFormat = VK_FORMAT_R32G32_SFLOAT;
constexpr auto kDepthIntervalUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
constexpr auto kForwardInputUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
constexpr VkImageSubresourceRange kColorRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceLayers kColorLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
constexpr VkImageUsageFlags kReflectedSampleUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;

struct ReflectionConstants {
  uint32_t width, height, maxSteps, debugView;
  glm::uvec4 history;
};
static_assert(sizeof(ReflectionConstants) == 32);

struct alignas(16) ReflectionRayConstants {
  ReflectionConstants screen;
  glm::uvec4 limits{};
  glm::vec4 sectionPlane{};
};
static_assert(sizeof(ReflectionRayConstants) == 64);

VkDescriptorSet reflectionDescriptorSet(const FrameRecordParams& frame, DeferredRasterDescriptorSetId id) {
  return frame.descriptorSet(frame.runtime.activeTechnique, deferredRasterDescriptorSetKey(id));
}

void imageBarrier(VkCommandBuffer command, VkImage image,
                  VkImageLayout oldLayout, VkImageLayout newLayout,
                  VkPipelineStageFlags2 sourceStage, VkAccessFlags2 sourceAccess,
                  VkPipelineStageFlags2 destinationStage, VkAccessFlags2 destinationAccess,
                  VkImageSubresourceRange range = kColorRange) {
  VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  barrier.srcStageMask = sourceStage;
  barrier.srcAccessMask = sourceAccess;
  barrier.dstStageMask = destinationStage;
  barrier.dstAccessMask = destinationAccess;
  barrier.oldLayout = oldLayout;
  barrier.newLayout = newLayout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = range;
  VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dependency.imageMemoryBarrierCount = 1;
  dependency.pImageMemoryBarriers = &barrier;
  vkCmdPipelineBarrier2(command, &dependency);
}
}  // namespace

struct ScreenReflectionPass::Impl {
  struct Image {
    VkImage handle{VK_NULL_HANDLE};
    VmaAllocation allocation{};
    VkImageView view{VK_NULL_HANDLE};
    VkDeviceSize bytes{};
  };

  struct ImageSlot {
    Image opaqueCopy;
    Image depthIntervals;
    Image surfaceIds;
    Image reflectedSamples;
    std::array<Image, kForwardScreenReflectionInputFormats.size()> forwardInputs;
    std::vector<VkImageView> depthIntervalViews;
    std::vector<VkDescriptorSet> depthIntervalSets;
    VkDescriptorSet multisampleDepthIntervalSet{VK_NULL_HANDLE};
    VkImage sceneColor{VK_NULL_HANDLE};
    VkImage pickIds{VK_NULL_HANDLE};
    VkImage sourceSamples{VK_NULL_HANDLE};
  };

  struct TracePipeline {
    VkDescriptorSetLayout setLayout{VK_NULL_HANDLE};
    VkDescriptorPool pool{VK_NULL_HANDLE};
    VkPipelineLayout layout{VK_NULL_HANDLE};
    gpu::ComputePipeline pipeline;
    std::vector<std::array<VkDescriptorSet, 2>> descriptors;
  };

  struct History {
    FrameScreenReflectionHistory revisions;
    std::shared_ptr<const void> shader;
    std::shared_ptr<const void> depthPyramidShader;
    std::shared_ptr<const void> multisamplePyramidShader;
    uint64_t rayTopology{};
    ScreenReflectionMode mode{};
    uint32_t index{};
    bool reprojected{};
  };

  std::shared_ptr<gpu::VulkanDevice> device;
  gpu::AllocationManager& allocator;
  gpu::PipelineManager& pipelines;
  TracePipeline scalar;
  TracePipeline scalarRay;
  TracePipeline multisample;
  TracePipeline multisampleRay;
  RenderTechniqueId technique{RenderTechniqueId::DeferredRaster};
  uint32_t samples{};
  uint32_t recordedSamples{};
  VkDescriptorSetLayout depthPyramidSetLayout{VK_NULL_HANDLE};
  VkDescriptorPool depthPyramidPool{VK_NULL_HANDLE};
  VkPipelineLayout depthPyramidPipelineLayout{VK_NULL_HANDLE};
  gpu::ComputePipeline depthPyramidPipeline;
  gpu::ComputePipeline multisampleDepthPyramidPipeline;
  VkDescriptorPool multisampleDepthPyramidPool{VK_NULL_HANDLE};
  uint32_t depthPyramidLevels{};
  bool depthPyramidSubmitted{};
  bool rayActive{};
  bool fullHistory{};
  bool historyInitialized{};
  bool recorded{};
  bool recordedPyramid{};
  std::array<Image, 2> history;
  std::optional<History> previous, pending;
  std::vector<ImageSlot> images;
  VkExtent2D extent{};
  VkDeviceSize bytes{};

  Impl(std::shared_ptr<gpu::VulkanDevice> deviceIn,
       gpu::AllocationManager& allocatorIn, gpu::PipelineManager& pipelinesIn)
      : device(std::move(deviceIn)), allocator(allocatorIn), pipelines(pipelinesIn) {}

  ~Impl() {
    destroyMultisampleResources();
    destroyTracePipeline(scalarRay);
    destroyTracePipeline(scalar);
    destroyDepthPyramid();
    for (auto& slot : images) {
      destroyImage(slot.opaqueCopy);
      destroyImage(slot.surfaceIds);
      for (auto& input : slot.forwardInputs) destroyImage(input);
    }
    for (auto& image : history) destroyImage(image);
  }

  void destroyImage(Image& image) noexcept {
    if (image.view) destroyVulkanImageView(device->device(), image.view, nullptr);
    if (image.handle)
      vmaDestroyImage(allocator.memoryManager()->allocator(), image.handle, image.allocation);
    bytes -= image.bytes;
    image = {};
  }

  void destroyTracePipeline(TracePipeline& variant) noexcept {
    pipelines.destroyPipeline(variant.pipeline);
    pipelines.destroyPipelineLayout(variant.layout);
    pipelines.destroyDescriptorPool(variant.pool);
    pipelines.destroyDescriptorSetLayout(variant.setLayout);
    variant = {};
  }

  void destroyMultisampleDepthPyramid() noexcept {
    pipelines.destroyPipeline(multisampleDepthPyramidPipeline);
    pipelines.destroyDescriptorPool(multisampleDepthPyramidPool);
    for (auto& slot : images)
      slot.multisampleDepthIntervalSet = VK_NULL_HANDLE;
  }

  void destroyMultisampleResources() noexcept {
    destroyMultisampleDepthPyramid();
    destroyTracePipeline(multisampleRay);
    destroyTracePipeline(multisample);
    for (auto& slot : images) {
      destroyImage(slot.reflectedSamples);
      slot.sourceSamples = VK_NULL_HANDLE;
    }
    samples = 0;
  }

  void destroyDepthPyramid() noexcept {
    pipelines.destroyPipeline(depthPyramidPipeline);
    pipelines.destroyPipelineLayout(depthPyramidPipelineLayout);
    pipelines.destroyDescriptorPool(depthPyramidPool);
    pipelines.destroyDescriptorSetLayout(depthPyramidSetLayout);
    for (auto& slot : images) {
      slot.depthIntervalSets.clear();
      for (const auto mip : slot.depthIntervalViews) {
        if (mip) destroyVulkanImageView(device->device(), mip, nullptr);
      }
      slot.depthIntervalViews.clear();
      destroyImage(slot.depthIntervals);
    }
    depthPyramidLevels = 0;
    depthPyramidSubmitted = false;
  }

  VkImageLayout depthInputLayout(bool sampleAware) const {
    return technique == RenderTechniqueId::ForwardRaster && !sampleAware
        ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
        : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
  }

  VkDescriptorSet createImageDescriptors(const ImageSlot& slot, const FrameResources& frame,
                                        VkDescriptorSetLayout layout, VkDescriptorPool descriptorPool,
                                        uint32_t historyIndex, bool sampleAware) {
    VkDescriptorSet descriptors{};
    VkDescriptorSetAllocateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    set.descriptorPool = descriptorPool;
    set.descriptorSetCount = 1;
    set.pSetLayouts = &layout;
    if (vkAllocateDescriptorSets(device->device(), &set, &descriptors) != VK_SUCCESS)
      throw std::runtime_error("could not allocate screen reflection descriptors");

    constexpr size_t forwardBindingOffset = 8;
    constexpr std::array<uint32_t, forwardBindingOffset + kForwardScreenReflectionInputFormats.size()>
        bindings{0, 1, 2, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    std::array<VkDescriptorImageInfo, bindings.size()> resources{{
        {{}, sampleAware ? frame.sceneColorMsaa.view : slot.opaqueCopy.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {{}, frame.sceneColor.view, VK_IMAGE_LAYOUT_GENERAL},
        // Forward retains its mixed depth/stencil layout on the resolved
        // attachment through opaque shading. The later transparent scope
        // makes both aspects read-only.
        {{}, sampleAware ? frame.depthSamplingViewMsaa : frame.depthSamplingView,
         depthInputLayout(sampleAware)},
        {{}, history[1u - historyIndex].view, VK_IMAGE_LAYOUT_GENERAL},
        {{}, history[historyIndex].view, VK_IMAGE_LAYOUT_GENERAL},
        {{}, slot.depthIntervals.view ? slot.depthIntervals.view : frame.depthSamplingView,
         slot.depthIntervals.view ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                 : depthInputLayout(false)},
        {{}, sampleAware ? frame.pickIdMsaa.view : (slot.surfaceIds.view ? slot.surfaceIds.view : frame.pickId.view),
         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {{}, slot.reflectedSamples.view, VK_IMAGE_LAYOUT_GENERAL},
    }};
    const bool forward = technique == RenderTechniqueId::ForwardRaster;
    if (forward) {
      for (size_t i = 0; i < slot.forwardInputs.size(); ++i)
        resources[forwardBindingOffset + i] = {{}, slot.forwardInputs[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    std::array<VkWriteDescriptorSet, bindings.size()> writes{};
    uint32_t writeCount = 0;
    for (size_t i = 0; i < resources.size(); ++i) {
      if ((bindings[i] == 11 && forward) || (bindings[i] == 12 && !sampleAware) ||
          (i >= forwardBindingOffset && !forward))
        continue;
      auto& write = writes[writeCount++];
      write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = descriptors;
      write.dstBinding = bindings[i];
      write.descriptorCount = 1;
      write.descriptorType = bindings[i] == 1 || bindings[i] == 9 || bindings[i] == 12
          ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      write.pImageInfo = &resources[i];
    }
    vkUpdateDescriptorSets(device->device(), writeCount, writes.data(), 0, nullptr);
    return descriptors;
  }

  void createImage(Image& target, VkExtent2D size, VkFormat format, VkImageUsageFlags usage,
                   uint32_t levels = 1, uint32_t layers = 1,
                   VkSampleCountFlagBits imageSamples = VK_SAMPLE_COUNT_1_BIT) {
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {size.width, size.height, 1};
    image.mipLevels = levels;
    image.arrayLayers = layers;
    image.samples = imageSamples;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = usage;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo allocation{};
    allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocationInfo allocated{};
    if (vmaCreateImage(allocator.memoryManager()->allocator(), &image, &allocation,
                       &target.handle, &target.allocation, &allocated) != VK_SUCCESS)
      throw std::runtime_error("could not allocate reflection image");
    target.bytes = allocated.size;
    bytes += target.bytes;

    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = target.handle;
    view.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
    if (createVulkanImageView(device->device(), &view, nullptr, &target.view) != VK_SUCCESS)
      throw std::runtime_error("could not create reflection image view");
  }

  void createDepthPyramid(const std::filesystem::path& shaderRoot,
                          const FrameResourceManager& frames) {
    const auto virtualLevels = static_cast<uint32_t>(std::bit_width(std::max(extent.width, extent.height)));
    if (virtualLevels < 2 || !device->enabledFeatures().shaderStorageImageExtendedFormats) return;

    // Mip zero is the existing native depth attachment. Store intervals only
    // for coarser mips, starting at physical mip zero of this half-size image.
    const uint32_t levels = virtualLevels - 1;
    const VkExtent2D firstMip{std::max(extent.width >> 1u, 1u), std::max(extent.height >> 1u, 1u)};
    VkImageFormatProperties format{};
    if (vkGetPhysicalDeviceImageFormatProperties(device->physicalDevice(), kDepthIntervalFormat,
            VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, kDepthIntervalUsage, 0, &format) != VK_SUCCESS ||
        firstMip.width > format.maxExtent.width || firstMip.height > format.maxExtent.height ||
        levels > format.maxMipLevels) {
      return;
    }

    const std::vector<VkDescriptorSetLayoutBinding> bindings{
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    depthPyramidSetLayout = pipelines.createDescriptorSetLayout(
        bindings, std::vector<VkDescriptorBindingFlags>(bindings.size()));
    depthPyramidPipelineLayout = pipelines.createPipelineLayout({depthPyramidSetLayout},
        {{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(gpu::HiZPushConstants)}});
    depthPyramidPipeline = pipelines.createComputePipeline(
        shaderRoot / "spv_shaders/screen_reflections_hiz.comp.spv", depthPyramidPipelineLayout,
        "screen-reflections-hiz");
    const auto setCount = static_cast<uint32_t>(images.size()) * levels;
    depthPyramidPool = pipelines.createDescriptorPool({{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, setCount},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, setCount}}, setCount);
    const std::vector<VkDescriptorSetLayout> layouts(levels, depthPyramidSetLayout);
    for (size_t image = 0; image < images.size(); ++image) {
      auto& slot = images[image];
      createImage(slot.depthIntervals, firstMip, kDepthIntervalFormat, kDepthIntervalUsage, levels);
      slot.depthIntervalViews.resize(levels);
      slot.depthIntervalSets.resize(levels);
      VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocation.descriptorPool = depthPyramidPool;
      allocation.descriptorSetCount = levels;
      allocation.pSetLayouts = layouts.data();
      if (vkAllocateDescriptorSets(device->device(), &allocation, slot.depthIntervalSets.data()) != VK_SUCCESS)
        throw std::runtime_error("could not allocate reflection depth mip descriptors");

      VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.image = slot.depthIntervals.handle;
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.format = kDepthIntervalFormat;
      for (uint32_t mip = 0; mip < levels; ++mip) {
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
        if (createVulkanImageView(device->device(), &view, nullptr, &slot.depthIntervalViews[mip]) != VK_SUCCESS)
          throw std::runtime_error("could not create reflection depth mip view");
        const VkDescriptorImageInfo source{{}, mip == 0 ? frames.frame(static_cast<uint32_t>(image))->depthSamplingView
                                                        : slot.depthIntervalViews[mip - 1],
            mip == 0 ? depthInputLayout(false) : VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo target{{}, slot.depthIntervalViews[mip], VK_IMAGE_LAYOUT_GENERAL};
        const auto set = slot.depthIntervalSets[mip];
        const std::array writes{
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                                 VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &source},
            VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &target}};
        vkUpdateDescriptorSets(device->device(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
      }
    }
    depthPyramidLevels = virtualLevels;
  }

  void createMultisampleDepthPyramid(const std::filesystem::path& shaderRoot,
                                     const FrameResourceManager& frames) {
    if (!depthPyramidPipeline)
      return;
    multisampleDepthPyramidPipeline = pipelines.createComputePipeline(
        shaderRoot / "spv_shaders/screen_reflections_hiz_msaa.comp.spv",
        depthPyramidPipelineLayout, "screen-reflections-hiz-msaa");
    const auto count = static_cast<uint32_t>(images.size());
    multisampleDepthPyramidPool = pipelines.createDescriptorPool({{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, count},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, count}}, count);
    for (uint32_t i = 0; i < count; ++i) {
      auto& slot = images[i];
      VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocation.descriptorPool = multisampleDepthPyramidPool;
      allocation.descriptorSetCount = 1;
      allocation.pSetLayouts = &depthPyramidSetLayout;
      auto& set = slot.multisampleDepthIntervalSet;
      if (vkAllocateDescriptorSets(device->device(), &allocation, &set) != VK_SUCCESS)
        throw std::runtime_error("could not allocate multisample reflection depth descriptors");
      const VkDescriptorImageInfo source{{}, frames.frame(i)->depthSamplingViewMsaa,
                                         VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
      const VkDescriptorImageInfo target{{}, slot.depthIntervalViews.front(), VK_IMAGE_LAYOUT_GENERAL};
      const std::array writes{
          VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                               VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &source},
          VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                               VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &target}};
      vkUpdateDescriptorSets(device->device(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
  }

  void recordDepthPyramid(VkCommandBuffer command, const ImageSlot& slot, bool sampleAware) const {
    constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr auto read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    constexpr auto write = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    const uint32_t levels = depthPyramidLevels - 1;
    const VkImageSubresourceRange mipRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
    // Every mip is rebuilt from this frame's opaque depth before any tracing.
    imageBarrier(command, slot.depthIntervals.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 compute, read, compute, write, mipRange);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE,
                      sampleAware ? multisampleDepthPyramidPipeline : depthPyramidPipeline);
    VkExtent2D source = extent;
    for (uint32_t mip = 0; mip < levels; ++mip) {
      const uint32_t virtualMip = mip + 1;
      const VkExtent2D target{std::max(extent.width >> virtualMip, 1u),
                              std::max(extent.height >> virtualMip, 1u)};
      const gpu::HiZPushConstants constants{source.width, source.height, virtualMip, 0};
      if (sampleAware && mip == 1u)
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, depthPyramidPipeline);
      const auto descriptorSet = sampleAware && mip == 0u
          ? slot.multisampleDepthIntervalSet : slot.depthIntervalSets[mip];
      vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, depthPyramidPipelineLayout,
                              0, 1, &descriptorSet, 0, nullptr);
      vkCmdPushConstants(command, depthPyramidPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                         0, sizeof(constants), &constants);
      vkCmdDispatch(command, (target.width + 7) / 8, (target.height + 7) / 8, 1);
      if (mip + 1 < levels) {
        imageBarrier(command, slot.depthIntervals.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                     compute, write, compute, read, {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1});
      }
      source = target;
    }
    imageBarrier(command, slot.depthIntervals.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 compute, write | read, compute, read, mipRange);
  }

  void createHistory(bool enabled) {
    if (enabled && screenReflectionHistoryFits(extent.width, extent.height)) {
      try {
        for (auto& image : history)
          createImage(image, extent, kHistoryFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
        if (historyBytes() <= kScreenReflectionHistoryBudget) {
          fullHistory = true;
          return;
        }
      } catch (const std::exception& error) {
        log::ContainerLogger::instance().renderer()->warn(
            "Screen reflection history unavailable: {}", error.what());
      }
      for (auto& image : history) destroyImage(image);
    }
    // The same pipelines support diagnostic views and the no-history route.
    for (auto& image : history)
      createImage(image, {1, 1}, kHistoryFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
  }

  VkDeviceSize historyBytes() const { return history[0].bytes + history[1].bytes; }

  bool createSurfaceIds(const FrameResourceManager& frames) {
    try {
      for (uint32_t image = 0; image < images.size(); ++image) {
        createImage(images[image].surfaceIds, extent, VK_FORMAT_R32_UINT,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        images[image].pickIds = frames.frame(image)->pickId.image;
      }
      return true;
    } catch (const std::exception& error) {
      for (auto& slot : images) destroyImage(slot.surfaceIds);
      log::ContainerLogger::instance().renderer()->warn(
          "Screen reflection surface IDs unavailable: {}", error.what());
      return false;
    }
  }

  static void appendRayBindings(std::vector<VkDescriptorSetLayoutBinding>& bindings) {
    // Appending to the private set retains the four-set layout on devices
    // whose maxBoundDescriptorSets is Vulkan's minimum of four.
    bindings.push_back({3, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
                        VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    for (uint32_t binding = 4; binding < 8; ++binding)
      bindings.push_back({binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                          VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
  }

  void createTracePipeline(TracePipeline& variant, const std::filesystem::path& shaderRoot,
                           const FrameResourceManager& frames, VkDescriptorSetLayout lightLayout,
                           VkDescriptorSetLayout sceneLayout, bool sampleAware, bool withRay) {
    const bool forward = technique == RenderTechniqueId::ForwardRaster;
    constexpr auto sampled = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    constexpr auto compute = VK_SHADER_STAGE_COMPUTE_BIT;
    std::vector<VkDescriptorSetLayoutBinding> bindings{
        {0, sampled, 1, compute, nullptr}, {1, storage, 1, compute, nullptr},
        {2, sampled, 1, compute, nullptr}, {8, sampled, 1, compute, nullptr},
        {9, storage, 1, compute, nullptr}, {10, sampled, 1, compute, nullptr}};
    if (forward) {
      for (uint32_t i = 0; i < kForwardScreenReflectionInputFormats.size(); ++i)
        bindings.push_back({13 + i, sampled, 1, compute, nullptr});
    } else {
      bindings.push_back({11, sampled, 1, compute, nullptr});
    }
    if (sampleAware)
      bindings.push_back({12, storage, 1, compute, nullptr});
    if (withRay)
      appendRayBindings(bindings);
    variant.setLayout = pipelines.createDescriptorSetLayout(bindings,
        std::vector<VkDescriptorBindingFlags>(bindings.size()));
    variant.layout = pipelines.createPipelineLayout({frames.lightingLayout(), lightLayout, sceneLayout, variant.setLayout},
        {{compute, 0, withRay ? sizeof(ReflectionRayConstants) : sizeof(ReflectionConstants)}});
    std::string suffix = forward ? "_forward" : "";
    if (sampleAware) suffix += "_msaa";
    if (withRay) suffix += "_ray";
    variant.pipeline = pipelines.createComputePipeline(shaderRoot / "spv_shaders" /
        ("screen_reflections" + suffix + ".comp.spv"), variant.layout, "screen-reflections" + suffix);
    const auto count = static_cast<uint32_t>(images.size() * history.size());
    std::vector<VkDescriptorPoolSize> poolSizes{{sampled, count * (forward ? 8u : 5u)},
                                                {storage, count * (sampleAware ? 3u : 2u)}};
    if (withRay) {
      poolSizes.push_back({VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, count});
      poolSizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count * 4});
    }
    variant.pool = pipelines.createDescriptorPool(poolSizes, count);
    variant.descriptors.resize(images.size());
    for (uint32_t image = 0; image < images.size(); ++image) {
      auto& descriptors = variant.descriptors[image];
      for (uint32_t i = 0; i < descriptors.size(); ++i)
        descriptors[i] = createImageDescriptors(images[image], *frames.frame(image), variant.setLayout,
                                                variant.pool, i, sampleAware);
    }
  }

  bool createMultisampleColor(const FrameResourceManager& frames) {
    const auto& registry = frames.resourceRegistry();
    const auto* color = registry.findBinding({technique, "scene-color-msaa"}, 0u);
    const auto* depth = registry.findBinding({technique, "scene-depth-msaa"}, 0u);
    if (!color || !depth || color->image.samples != depth->image.samples ||
        (color->image.usage & VK_IMAGE_USAGE_SAMPLED_BIT) == 0 ||
        (technique == RenderTechniqueId::DeferredRaster && !registry.findBinding({technique, "pick-id-msaa"}, 0u)))
      return false;
    const uint32_t count = sampleCountToSamples(color->image.samples);
    if (count < 2u || count > 16u || !queryRendererMsaaDeviceSupport(device->physicalDevice()).standardSampleLocations)
      return false;
    VkImageFormatProperties format{};
    if (vkGetPhysicalDeviceImageFormatProperties(device->physicalDevice(), kColorFormat, VK_IMAGE_TYPE_2D,
            VK_IMAGE_TILING_OPTIMAL, kReflectedSampleUsage, 0, &format) != VK_SUCCESS ||
        count > format.maxArrayLayers || extent.width > format.maxExtent.width || extent.height > format.maxExtent.height)
      return false;

    for (uint32_t i = 0; i < images.size(); ++i) {
      auto& slot = images[i];
      createImage(slot.reflectedSamples, extent, kColorFormat, kReflectedSampleUsage, 1u, count);
      slot.sourceSamples = frames.frame(i)->sceneColorMsaa.image;
    }
    samples = count;
    return true;
  }

  void createForwardInputs(VkSampleCountFlagBits sampleCount) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device->physicalDevice(), &properties);
    constexpr uint32_t attachmentCount = 1 + kForwardScreenReflectionInputFormats.size();
    if (properties.limits.maxColorAttachments < attachmentCount ||
        properties.limits.maxFragmentOutputAttachments < attachmentCount)
      throw std::runtime_error("Forward screen reflections require five color attachments");
    for (const auto format : kForwardScreenReflectionInputFormats) {
      VkImageFormatProperties support{};
      if (vkGetPhysicalDeviceImageFormatProperties(device->physicalDevice(), format, VK_IMAGE_TYPE_2D,
              VK_IMAGE_TILING_OPTIMAL, kForwardInputUsage, 0, &support) != VK_SUCCESS ||
          (support.sampleCounts & sampleCount) == 0 ||
          extent.width > support.maxExtent.width || extent.height > support.maxExtent.height)
        throw std::runtime_error("Forward opaque reflection inputs do not support the active resolution or MSAA count");
    }
    for (auto& slot : images) {
      for (size_t i = 0; i < slot.forwardInputs.size(); ++i)
        createImage(slot.forwardInputs[i], extent, kForwardScreenReflectionInputFormats[i],
                    kForwardInputUsage, 1, 1, sampleCount);
    }
  }

  void bindRayScene(VkDescriptorSet set, const RaySurfaceGpuBindings& scene) {
    // The same image fence guards both the ray surface generation and this
    // descriptor set. The graph orders the new AS build before this pass.
    const std::array<VkDescriptorBufferInfo, 4> buffers{{
        {scene.triangles, 0, scene.trianglesSize}, {scene.instances, 0, scene.instancesSize},
        {scene.surfaceTriangles, 0, scene.surfaceTrianglesSize},
        {scene.surfaceInstances, 0, scene.surfaceInstancesSize},
    }};
    VkWriteDescriptorSetAccelerationStructureKHR acceleration{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &scene.tlas};
    std::array<VkWriteDescriptorSet, 5> writes{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &acceleration, set, 3, 0, 1,
                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR};
    for (uint32_t index = 0; index < buffers.size(); ++index) {
      writes[index + 1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, index + 4, 0, 1,
                           VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[index]};
    }
    vkUpdateDescriptorSets(device->device(), static_cast<uint32_t>(writes.size()),
                           writes.data(), 0, nullptr);
  }
};

ScreenReflectionPass::ScreenReflectionPass(std::shared_ptr<gpu::VulkanDevice> device,
                                           gpu::AllocationManager& allocator,
                                           gpu::PipelineManager& pipelines)
    : impl_(std::make_unique<Impl>(std::move(device), allocator, pipelines)) {}

ScreenReflectionPass::~ScreenReflectionPass() = default;

void ScreenReflectionPass::createResources(const std::filesystem::path& shaderRoot,
                                           const FrameResourceManager& frames, VkExtent2D extent,
                                           VkDescriptorSetLayout lightLayout,
                                           VkDescriptorSetLayout sceneLayout, RenderTechniqueId technique,
                                           ScreenReflectionMode mode, bool requestRayFallback, bool enableHistory) {
  auto& state = *impl_;
  state.extent = extent;
  state.technique = technique;
  const bool forward = technique == RenderTechniqueId::ForwardRaster;
  const auto nativeSamples = frames.frame(0)->sceneColorMsaa.samples;
  const bool forwardMsaa = forward && nativeSamples != VK_SAMPLE_COUNT_1_BIT;
  const auto count = static_cast<uint32_t>(frames.frameCount());
  state.images.resize(count);
  if (forward) state.createForwardInputs(nativeSamples);
  const bool hasSurfaceIds = screenReflectionModeUsesHistory(mode) && (forward || state.createSurfaceIds(frames));
  state.createHistory(enableHistory && hasSurfaceIds);
  for (uint32_t image = 0; image < count; ++image) {
    auto& slot = state.images[image];
    slot.sceneColor = frames.frame(image)->sceneColor.image;
    if (!forwardMsaa)
      state.createImage(slot.opaqueCopy, extent, kColorFormat, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  }
  try {
    state.createDepthPyramid(shaderRoot, frames);
  } catch (const std::exception& error) {
    state.destroyDepthPyramid();
    log::ContainerLogger::instance().renderer()->warn(
        "Screen reflection depth pyramid unavailable: {}", error.what());
  }
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(state.device->physicalDevice(), &properties);
  // Scene (3), lighting (2) and the ray inputs (4).
  const bool canUseRay = requestRayFallback && state.device->rayQueriesEnabled() &&
      properties.limits.maxPerStageDescriptorStorageBuffers >= 9 &&
      properties.limits.maxDescriptorSetStorageBuffers >= 9;
  const auto createTrace = [&](bool sampleAware) {
    auto& trace = sampleAware ? state.multisample : state.scalar;
    auto& ray = sampleAware ? state.multisampleRay : state.scalarRay;
    state.createTracePipeline(trace, shaderRoot, frames, lightLayout, sceneLayout, sampleAware, false);
    if (!canUseRay) return;
    try {
      state.createTracePipeline(ray, shaderRoot, frames, lightLayout, sceneLayout, sampleAware, true);
    } catch (const std::exception& error) {
      state.destroyTracePipeline(ray);
      log::ContainerLogger::instance().renderer()->warn(
          "Screen reflection ray fallback unavailable: {}", error.what());
    }
  };
  const auto createMultisampleTrace = [&] {
    if (!state.createMultisampleColor(frames)) return false;
    try {
      state.createMultisampleDepthPyramid(shaderRoot, frames);
    } catch (const std::exception& error) {
      if (!forward) throw;
      state.destroyMultisampleDepthPyramid();
      state.destroyDepthPyramid();
      log::ContainerLogger::instance().renderer()->warn(
          "Forward multisampled reflection depth pyramid unavailable: {}", error.what());
    }
    createTrace(true);
    return true;
  };
  if (forwardMsaa) {
    if (!createMultisampleTrace())
      throw std::runtime_error("Forward screen reflections require sampleable native opaque color and depth");
  } else {
    createTrace(false);
    if (!forward) {
      try {
        createMultisampleTrace();
      } catch (const std::exception& error) {
        state.destroyMultisampleResources();
        log::ContainerLogger::instance().renderer()->warn(
            "Multisampled screen reflections unavailable: {}", error.what());
      }
    }
  }
}

bool ScreenReflectionPass::ready(const FrameRecordParams& frame) const {
  const auto technique = frame.runtime.activeTechnique;
  const bool forward = technique == RenderTechniqueId::ForwardRaster;
  return (impl_->scalar.pipeline || (forward && impl_->multisample.pipeline)) &&
      frame.runtime.imageIndex < impl_->images.size() &&
      frame.debug.screenReflections != ScreenReflectionMode::Off &&
      technique == impl_->technique &&
      frame.debug.displayMode == 0 &&
      reflectionDescriptorSet(frame, DeferredRasterDescriptorSetId::FrameLighting) &&
      reflectionDescriptorSet(frame, DeferredRasterDescriptorSetId::Light) &&
      reflectionDescriptorSet(frame, DeferredRasterDescriptorSetId::Scene) &&
      (!forward || hasForwardRasterReflectionLightingInputs(frame));
}

std::array<VkImageView, kForwardScreenReflectionInputFormats.size()>
ScreenReflectionPass::forwardInputViews(uint32_t imageIndex) const {
  std::array<VkImageView, kForwardScreenReflectionInputFormats.size()> views{};
  if (imageIndex < impl_->images.size()) {
    const auto& inputs = impl_->images[imageIndex].forwardInputs;
    for (size_t i = 0; i < views.size(); ++i) views[i] = inputs[i].view;
  }
  return views;
}

void ScreenReflectionPass::prepareForwardInputs(VkCommandBuffer command, uint32_t imageIndex) {
  for (const auto& input : impl_->images[imageIndex].forwardInputs) {
    imageBarrier(command, input.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_NONE, 0,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  }
}

bool capturesRawScreenReflectionDiagnostic(const FrameRecordParams& frame) {
  const auto* reflections = frame.services.screenReflectionPass;
  return frame.screenshot.sceneLinear && !frame.debug.fullWireframe() &&
      screenReflectionDebugView(frame.debug.screenReflections) != 0u &&
      reflections && reflections->ready(frame);
}

bool ScreenReflectionPass::wantsRayScene(const FrameRecordParams& frame) const {
  return rayFallbackAvailable() && !frame.debug.fullWireframe() &&
      !screenReflectionModeIsTraceDiagnostic(frame.debug.screenReflections) && ready(frame);
}

bool ScreenReflectionPass::wantsSurfaceIds(const FrameRecordParams& frame) const {
  return frame.runtime.activeTechnique == RenderTechniqueId::DeferredRaster &&
      !frame.debug.fullWireframe() && ready(frame) &&
      screenReflectionModeUsesHistory(frame.debug.screenReflections) &&
      impl_->images[frame.runtime.imageIndex].surfaceIds.handle &&
      !(multisampleColorReady(frame) && usesMultisampleOit(frame));
}

bool ScreenReflectionPass::multisampleColorReady(const FrameRecordParams& frame) const {
  if (!ready(frame) || !impl_->multisample.pipeline)
    return false;

  const auto technique = frame.runtime.activeTechnique;
  const auto& slot = impl_->images[frame.runtime.imageIndex];
  const auto* color = frame.imageBinding(technique, "scene-color-msaa");
  const auto* depth = frame.imageBinding(technique, "scene-depth-msaa");
  if (!color || !depth || color->image != slot.sourceSamples || color->samples != depth->samples ||
      !slot.reflectedSamples.view)
    return false;
  if (technique == RenderTechniqueId::ForwardRaster)
    return true;

  const auto* ids = frame.imageBinding(technique, "pick-id-msaa");
  return ids && color->samples == ids->samples &&
      deferredRasterDescriptorSet(frame, DeferredRasterDescriptorSetId::FrameLightingMsaa);
}

VkImage ScreenReflectionPass::multisampleColorImage(uint32_t imageIndex) const {
  return imageIndex < impl_->images.size()
      ? impl_->images[imageIndex].reflectedSamples.handle : VK_NULL_HANDLE;
}

VkImageView ScreenReflectionPass::multisampleColorView(uint32_t imageIndex) const {
  return imageIndex < impl_->images.size()
      ? impl_->images[imageIndex].reflectedSamples.view : VK_NULL_HANDLE;
}

uint32_t ScreenReflectionPass::recordedSamples() const { return impl_->recordedSamples; }
bool ScreenReflectionPass::rayFallbackAvailable() const {
  return impl_->scalarRay.pipeline || impl_->multisampleRay.pipeline;
}
bool ScreenReflectionPass::rayFallbackActive() const { return impl_->rayActive; }
VkDeviceSize ScreenReflectionPass::allocationBytes() const { return impl_->bytes; }
VkDeviceSize ScreenReflectionPass::depthPyramidAllocationBytes() const {
  VkDeviceSize result = 0;
  for (const auto& slot : impl_->images) result += slot.depthIntervals.bytes;
  return result;
}
uint32_t ScreenReflectionPass::depthPyramidMipLevels() const { return impl_->depthPyramidLevels; }
bool ScreenReflectionPass::depthPyramidUsed() const { return impl_->depthPyramidSubmitted; }
VkDeviceSize ScreenReflectionPass::historyAllocationBytes() const { return impl_->historyBytes(); }
VkDeviceSize ScreenReflectionPass::surfaceIdAllocationBytes() const {
  VkDeviceSize result = 0;
  for (const auto& slot : impl_->images) result += slot.surfaceIds.bytes;
  return result;
}
bool ScreenReflectionPass::historyAvailable() const { return impl_->fullHistory; }
bool ScreenReflectionPass::historyReprojected() const {
  return impl_->previous && impl_->previous->reprojected;
}

void ScreenReflectionPass::recordSurfaceIds(VkCommandBuffer command, const FrameRecordParams& frame) {
  const auto& state = *impl_;
  const auto& slot = state.images[frame.runtime.imageIndex];
  constexpr auto readOnly = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr auto copy = VK_PIPELINE_STAGE_2_COPY_BIT;
  constexpr auto transferRead = VK_ACCESS_2_TRANSFER_READ_BIT;
  constexpr auto transferWrite = VK_ACCESS_2_TRANSFER_WRITE_BIT;
  // Transparent picking reuses the G-buffer ID image after this copy.
  imageBarrier(command, slot.pickIds, readOnly, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
      copy, transferRead);
  imageBarrier(command, slot.surfaceIds.handle, VK_IMAGE_LAYOUT_UNDEFINED,
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0, copy, transferWrite);
  const VkImageCopy region{kColorLayers, {}, kColorLayers, {}, {state.extent.width, state.extent.height, 1}};
  vkCmdCopyImage(command, slot.pickIds, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      slot.surfaceIds.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  imageBarrier(command, slot.pickIds, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readOnly,
      copy, transferRead, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  imageBarrier(command, slot.surfaceIds.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, readOnly,
      copy, transferWrite, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

void ScreenReflectionPass::record(VkCommandBuffer command, const FrameRecordParams& frame) {
  if (!ready(frame)) return;
  auto& state = *impl_;
  const auto& slot = state.images[frame.runtime.imageIndex];
  const auto mode = frame.debug.screenReflections;
  const auto technique = frame.runtime.activeTechnique;
  const bool forward = technique == RenderTechniqueId::ForwardRaster;
  const bool sampleAware = multisampleColorReady(frame) && (forward || usesMultisampleOit(frame));
  const auto& screen = sampleAware ? state.multisample : state.scalar;
  const auto& ray = sampleAware ? state.multisampleRay : state.scalarRay;
  if (!screen.pipeline) return;
  const auto rayScene = ray.pipeline && wantsRayScene(frame) && frame.services.rayShadowManager
      ? frame.services.rayShadowManager->surfaceBindings(frame.runtime.imageIndex) : RaySurfaceGpuBindings{};
  state.rayActive = static_cast<bool>(rayScene);
  const auto& variant = state.rayActive ? ray : screen;
  const auto layout = variant.layout;
  const auto& pipeline = variant.pipeline;
  const bool hasSurfaceIds = forward || sampleAware || wantsSurfaceIds(frame);
  const bool saveHistory = state.fullHistory && hasSurfaceIds && screenReflectionModeUsesHistory(mode);
  const bool usePyramid = state.depthPyramidLevels != 0 &&
      (!sampleAware || state.multisampleDepthPyramidPipeline);
  const uint64_t rayTopology = state.rayActive && saveHistory
      ? frame.services.rayShadowManager->surfaceMotionSnapshot(frame.runtime.imageIndex).topology : 0;
  const auto shader = pipeline.contentIdentity();
  const auto depthPyramidShader = usePyramid ? state.depthPyramidPipeline.contentIdentity() : nullptr;
  const auto multisamplePyramidShader = usePyramid && sampleAware
      ? state.multisampleDepthPyramidPipeline.contentIdentity() : nullptr;
  const bool reproject = saveHistory && state.previous && state.previous->mode == mode &&
      state.previous->revisions == frame.reflectionHistory && state.previous->shader == shader &&
      state.previous->depthPyramidShader == depthPyramidShader &&
      state.previous->multisamplePyramidShader == multisamplePyramidShader &&
      state.previous->rayTopology == rayTopology;
  const uint32_t index = state.previous ? 1u - state.previous->index : 0u;
  const auto descriptors = variant.descriptors[frame.runtime.imageIndex][index];
  if (state.rayActive) state.bindRayScene(descriptors, rayScene);
  constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  for (const auto& image : state.history) {
    imageBarrier(command, image.handle,
        state.historyInitialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_GENERAL, state.historyInitialized ? compute : VK_PIPELINE_STAGE_2_NONE,
        state.historyInitialized ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : 0,
        compute,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  }
  constexpr auto readOnly = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
  constexpr auto allCommands = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  constexpr auto memoryReadWrite = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
  constexpr auto attachment = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  constexpr auto colorOutput = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  constexpr auto storageWrite = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
  constexpr auto sampledRead = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  if (forward) {
    for (const auto& input : slot.forwardInputs)
      imageBarrier(command, input.handle, attachment, readOnly, colorOutput,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, compute, sampledRead);
  }
  const VkImageSubresourceRange sampleLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, state.samples};
  if (sampleAware) {
    imageBarrier(command, slot.sourceSamples, attachment, readOnly,
        colorOutput, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, compute, sampledRead);
    imageBarrier(command, slot.sceneColor, readOnly, general,
        allCommands, memoryReadWrite, compute, storageWrite);
    imageBarrier(command, slot.reflectedSamples.handle, VK_IMAGE_LAYOUT_UNDEFINED, general,
        allCommands, VK_ACCESS_2_MEMORY_READ_BIT, compute, storageWrite, sampleLayers);
  } else {
    constexpr auto copy = VK_PIPELINE_STAGE_2_COPY_BIT;
    constexpr auto copyRead = VK_ACCESS_2_TRANSFER_READ_BIT;
    constexpr auto copyWrite = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    constexpr auto copySource = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    constexpr auto copyDestination = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    imageBarrier(command, slot.opaqueCopy.handle, VK_IMAGE_LAYOUT_UNDEFINED, copyDestination,
        allCommands, VK_ACCESS_2_MEMORY_READ_BIT, copy, copyWrite);
    imageBarrier(command, slot.sceneColor, readOnly, copySource,
        allCommands, memoryReadWrite, copy, copyRead);
    const VkImageCopy region{kColorLayers, {}, kColorLayers, {},
        {state.extent.width, state.extent.height, 1}};
    vkCmdCopyImage(command, slot.sceneColor, copySource, slot.opaqueCopy.handle, copyDestination, 1, &region);
    imageBarrier(command, slot.opaqueCopy.handle, copyDestination, readOnly,
        copy, copyWrite, compute, sampledRead);
    imageBarrier(command, slot.sceneColor, copySource, general,
        copy, copyRead, compute, storageWrite);
  }
  // G-buffer and GTAO producers previously exposed their attachments to the
  // lighting fragments. This consumer also needs compute-stage visibility.
  VkMemoryBarrier2 gbuffer{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  gbuffer.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  gbuffer.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
  gbuffer.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  gbuffer.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
  VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dependency.memoryBarrierCount = 1;
  dependency.pMemoryBarriers = &gbuffer;
  vkCmdPipelineBarrier2(command, &dependency);
  if (usePyramid) state.recordDepthPyramid(command, slot, sampleAware);

  vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  const auto frameLighting = sampleAware && !forward ? DeferredRasterDescriptorSetId::FrameLightingMsaa
                                                    : DeferredRasterDescriptorSetId::FrameLighting;
  const std::array sets{reflectionDescriptorSet(frame, frameLighting),
      reflectionDescriptorSet(frame, DeferredRasterDescriptorSetId::Light),
      reflectionDescriptorSet(frame, DeferredRasterDescriptorSetId::Scene),
      descriptors};
  vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0,
      static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);
  const ReflectionConstants constants{state.extent.width, state.extent.height,
      screenReflectionStepLimit(mode), screenReflectionDebugView(mode),
      {saveHistory ? 1u : 0u, reproject ? 1u : 0u, usePyramid ? state.depthPyramidLevels : 0u,
       hasSurfaceIds ? 1u : 0u}};
  if (state.rayActive) {
    const auto* clip = frame.pushConstants.bindless;
    const ReflectionRayConstants rayConstants{constants,
        {rayScene.instanceCount, rayScene.triangleCount, clip ? clip->sectionPlaneEnabled : 0u, 0u},
        clip ? clip->sectionPlane : glm::vec4{}};
    vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rayConstants), &rayConstants);
  } else {
    vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
  }
  vkCmdDispatch(command, (state.extent.width + 7u) / 8u, (state.extent.height + 7u) / 8u, 1);

  if (sampleAware) {
    imageBarrier(command, slot.reflectedSamples.handle, general, readOnly,
        compute, storageWrite, compute, sampledRead, sampleLayers);
    imageBarrier(command, slot.sourceSamples, readOnly, attachment,
        compute, sampledRead, colorOutput, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                           VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  }
  imageBarrier(command, slot.sceneColor, general, readOnly,
      compute, storageWrite, allCommands, memoryReadWrite);
  state.recorded = true;
  state.recordedSamples = sampleAware ? state.samples : 1u;
  state.recordedPyramid = usePyramid;
  state.pending = saveHistory
      ? std::optional{Impl::History{frame.reflectionHistory, shader, depthPyramidShader, multisamplePyramidShader,
                                    rayTopology, mode, index, reproject}}
      : std::nullopt;
}

void ScreenReflectionPass::onSubmitted(bool recorded) noexcept {
  auto& state = *impl_;
  state.depthPyramidSubmitted = recorded && state.recorded && state.recordedPyramid;
  if (recorded && state.recorded) {
    state.historyInitialized = true;
    state.previous = std::move(state.pending);
  } else {
    state.previous.reset();
    state.recordedSamples = 0;
  }
  state.pending.reset();
  state.recorded = false;
  state.recordedPyramid = false;
}

}  // namespace container::renderer
