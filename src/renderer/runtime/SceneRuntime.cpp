#include "Container/renderer/runtime/SceneRuntime.h"

#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/FrameSubmission.h"
#include "Container/renderer/core/ScreenshotCaptureRecorder.h"
#include "Container/renderer/platform/VulkanContext.h"
#include "Container/renderer/resources/CommandBufferManager.h"
#include "Container/renderer/scene/SceneRasterPassRecorder.h"
#include "Container/utility/FileLoader.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/ShaderModule.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/VkResultToString.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>
#include <memory>
#include <stdexcept>
#include <thread>

namespace container::renderer {
namespace {
using gpu::requireVkSuccess;
using Position = std::array<float, 3>;
namespace fs = std::filesystem;

void checkFinite(std::span<const float> values) {
  if (!std::ranges::all_of(values, [](float v) { return std::isfinite(v); }))
    throw std::invalid_argument("Scene coordinates and transforms must be finite");
}

class Buffer {
 public:
  Buffer(gpu::VulkanMemoryManager& memory, VkDeviceSize size, VkBufferUsageFlags usage)
      : memory_(memory), size_(size), allocation_(memory.createBuffer(
            size, usage, VMA_MEMORY_USAGE_AUTO, VMA_ALLOCATION_CREATE_MAPPED_BIT |
            (usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT :
                                                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT))) {}
  ~Buffer() { memory_.destroyBuffer(allocation_); }
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;

  [[nodiscard]] gpu::BufferSlice slice() const { return {allocation_.buffer, 0, size_}; }
  [[nodiscard]] VkDescriptorBufferInfo descriptor() const { return {allocation_.buffer, 0, size_}; }

  void upload(const void* data) {
    std::memcpy(mapped(), data, static_cast<size_t>(size_));
    requireVkSuccess(vmaFlushAllocation(memory_.allocator(), allocation_.allocation, 0, size_), "Flush host upload");
  }
  std::vector<std::uint8_t> pixels(VkFormat format) const {
    auto* bytes = mapped();
    requireVkSuccess(vmaInvalidateAllocation(memory_.allocator(), allocation_.allocation, 0, size_), "Read frame");
    std::vector<std::uint8_t> result(bytes, bytes + size_);
    if (format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_B8G8R8A8_UNORM)
      for (size_t i = 0; i < result.size(); i += 4) std::swap(result[i], result[i + 2]);
    return result;
  }

 private:
  std::uint8_t* mapped() const {
    auto* data = allocation_.allocation_info.pMappedData;
    if (!data) throw std::runtime_error("Scene host requires a mappable allocation");
    return static_cast<std::uint8_t*>(data);
  }
  gpu::VulkanMemoryManager& memory_;
  VkDeviceSize size_;
  gpu::AllocatedBuffer allocation_;
};

struct Geometry {
  Buffer vertices, indices, objects;
  ProviderSceneExtraction extraction;
  std::vector<DrawCommand> draws;

  Geometry(gpu::VulkanMemoryManager& memory, std::span<const Position> positions,
           std::span<const uint32_t> elements, std::span<const gpu::ObjectData> transforms,
           const scene::SceneProviderRegistry& registry)
      : vertices(memory, positions.size_bytes(), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT),
        indices(memory, elements.size_bytes(), VK_BUFFER_USAGE_INDEX_BUFFER_BIT),
        objects(memory, transforms.size_bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
        extraction(extractProviderSceneFrameInputs(registry)) {
    vertices.upload(positions.data());
    indices.upload(elements.data());
    objects.upload(transforms.data());
    const auto& snapshot = extraction.snapshots.at(0);
    draws.reserve(extraction.rasterBatches.at(0).opaqueBatchCount);
    for (const auto& batch : snapshot.triangleBatches)
      draws.push_back({static_cast<uint32_t>(draws.size()), batch.firstIndex, batch.indexCount, batch.instanceCount});
  }
};

std::unique_ptr<Geometry> prepareScene(gpu::VulkanMemoryManager& memory, std::span<const RuntimeMesh> meshes,
                                       uint64_t revision, uint32_t storageRange, VkDeviceSize maxBufferSize) {
  if (meshes.empty() || meshes.size() > std::min<VkDeviceSize>(storageRange, maxBufferSize) / sizeof(gpu::ObjectData))
    throw std::invalid_argument("Expected at least one mesh within the device object buffer range");
  std::vector<Position> vertices;
  std::vector<uint32_t> indices;
  std::vector<gpu::ObjectData> objects;
  std::vector<scene::SceneProviderTriangleBatch> batches;
  for (const auto& mesh : meshes) {
    if (mesh.positions.empty() || mesh.indices.empty() || mesh.indices.size() % 3 != 0)
      throw std::invalid_argument("Each mesh requires vertices and complete indexed triangles");
    if (mesh.positions.size() > UINT32_MAX - vertices.size() || mesh.indices.size() > UINT32_MAX - indices.size())
      throw std::invalid_argument("The scene exceeds the 32-bit draw index range");
    if (vertices.size() + mesh.positions.size() > maxBufferSize / sizeof(Position) ||
        indices.size() + mesh.indices.size() > maxBufferSize / sizeof(uint32_t))
      throw std::invalid_argument("Scene vertex or index data exceeds the device's maximum buffer size");
    checkFinite(mesh.worldFromLocal);
    for (const auto& position : mesh.positions) checkFinite(position);
    batches.push_back({.firstIndex = static_cast<uint32_t>(indices.size()),
                       .indexCount = static_cast<uint32_t>(mesh.indices.size()), .doubleSided = true});
    for (auto index : mesh.indices) {
      if (index >= mesh.positions.size()) throw std::invalid_argument("Mesh index exceeds supplied positions");
      indices.push_back(static_cast<uint32_t>(vertices.size()) + index);
    }
    vertices.insert(vertices.end(), mesh.positions.begin(), mesh.positions.end());
    objects.emplace_back().model = glm::make_mat4(mesh.worldFromLocal.data());
  }
  scene::MeshSceneProvider provider({"host"});
  provider.update({.primitiveCount = batches.size(), .instanceCount = objects.size(),
                   .triangleBatches = std::move(batches), .triangleBatchesAuthoritative = true},
                  {.geometry = revision, .instances = revision});
  scene::SceneProviderRegistry registry;
  registry.registerProvider(provider);
  return std::make_unique<Geometry>(memory, vertices, indices, objects, registry);
}

struct Shader {
  VkDevice device;
  VkShaderModule module;
  Shader(VkDevice device, const fs::path& path)
      : device(device), module(gpu::createShaderModule(device, util::readFile(path))) {}
  ~Shader() { destroyOwnedShaderModule(device, module, nullptr); }
  Shader(const Shader&) = delete;
  Shader& operator=(const Shader&) = delete;
};

constexpr auto colorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr auto depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
constexpr auto depthFormat = VK_FORMAT_D32_SFLOAT;

gpu::RenderingPass capturePass(VkFormat format) {
  const auto attachment = [](VkFormat format, VkImageLayout layout) {
    return VkAttachmentDescription{.format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = layout};
  };
  return {.attachments = {attachment(format, colorLayout), attachment(depthFormat, depthLayout)},
          .colors = {{0, colorLayout}}, .depth = {1, depthLayout},
          .colorFormats = {format}, .depthFormat = depthFormat};
}

// The editor's geometry diagnostic shaders expose object identity without a
// material library. Use the same scene ABI, dynamic rendering and draw planner.
VkPipeline geometryPipeline(gpu::PipelineManager& manager, VkDevice device, VkPipelineLayout layout,
                            gpu::RenderingPass& pass, const fs::path& shaders) {
  Shader vertex(device, shaders / "geometry_debug.vert.spv");
  Shader fragment(device, shaders / "geometry_debug.frag.spv");
  VkPipelineShaderStageCreateInfo stages[] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
       .module = vertex.module, .pName = "vertMain"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = fragment.module, .pName = "fragMain"}};
  const VkVertexInputBindingDescription binding{0, sizeof(Position), VK_VERTEX_INPUT_RATE_VERTEX};
  const VkVertexInputAttributeDescription attribute{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
  VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  input.vertexBindingDescriptionCount = input.vertexAttributeDescriptionCount = 1;
  input.pVertexBindingDescriptions = &binding;
  input.pVertexAttributeDescriptions = &attribute;
  VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  viewport.viewportCount = viewport.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  raster.lineWidth = 1.f;
  VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  depth.depthTestEnable = depth.depthWriteEnable = VK_TRUE;
  depth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
  VkPipelineColorBlendAttachmentState color{.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
  VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  blend.attachmentCount = 1;
  blend.pAttachments = &color;
  const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dynamic.dynamicStateCount = 2;
  dynamic.pDynamicStates = states;
  RenderingGraphicsPipelineCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  info.stageCount = 2;
  info.pStages = stages;
  info.pVertexInputState = &input;
  info.pInputAssemblyState = &assembly;
  info.pViewportState = &viewport;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &samples;
  info.pDepthStencilState = &depth;
  info.pColorBlendState = &blend;
  info.pDynamicState = &dynamic;
  info.layout = layout;
  info.renderPass = &pass;
  return manager.createGraphicsPipeline(info, "runtime_geometry");
}

class DepthTarget {
 public:
  DepthTarget(VkDevice device, VmaAllocator allocator, VkExtent2D extent)
      : device_(device), allocator_(allocator) {
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = depthFormat;
    image.extent = {extent.width, extent.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    requireVkSuccess(vmaCreateImage(allocator_, &image, &allocation, &image_, &allocation_, nullptr),
                     "Create geometry capture depth image");
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = image_;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = depthFormat;
    view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    auto result = createVulkanImageView(device_, &view, nullptr, &view_);
    if (result != VK_SUCCESS) {
      vmaDestroyImage(allocator_, image_, allocation_);
      requireVkSuccess(result, "Create geometry capture depth view");
    }
  }
  ~DepthTarget() {
    destroyVulkanImageView(device_, view_, nullptr);
    vmaDestroyImage(allocator_, image_, allocation_);
  }
  DepthTarget(const DepthTarget&) = delete;
  DepthTarget& operator=(const DepthTarget&) = delete;
  VkImageView view() const { return view_; }

 private:
  VkDevice device_;
  VmaAllocator allocator_;
  VkImage image_{};
  VmaAllocation allocation_{};
  VkImageView view_{};
};

// Replacing this unit is transactional, including the depth view, pipeline
// and readback allocation. No references into it survive render().
struct Targets {
  gpu::SwapChainManager color;
  std::unique_ptr<DepthTarget> depth;
  std::unique_ptr<Buffer> readback;
  gpu::RenderingPass pass;
  gpu::PipelineManager pipelines;
  VkPipelineLayout layout{};
  VkDescriptorSet set{};
  VkPipeline pipeline{};

  Targets(const gpu::VulkanDevice& gpu, gpu::VulkanMemoryManager& memory, const fs::path& shaders, VkExtent2D extent)
      : color(gpu.physicalDevice(), gpu.device(), extent, 1), pipelines(gpu.device()) {
    color.initialize();
    if (!color.offscreen() || color.swapChain() || !color.supportsTransferSrc())
      throw std::runtime_error("Expected a readable offscreen scene target");
    depth = std::make_unique<DepthTarget>(gpu.device(), memory.allocator(), extent);
    readback = std::make_unique<Buffer>(memory, VkDeviceSize{extent.width} * extent.height * 4,
                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    pass = capturePass(color.imageFormat());
    const auto descriptors = pipelines.createDescriptorSetLayout({
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}}, {});
    const auto pool = pipelines.createDescriptorPool(
        {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, 1);
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &descriptors;
    requireVkSuccess(vkAllocateDescriptorSets(gpu.device(), &alloc, &set), "Allocate geometry scene descriptors");
    layout = pipelines.createPipelineLayout({descriptors}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                                            0, sizeof(gpu::BindlessPushConstants)}});
    pipeline = geometryPipeline(pipelines, gpu.device(), layout, pass, shaders);
  }

  void bind(VkDevice device, const Buffer& camera, const Buffer& objects, const Buffer& clip) const {
    const VkDescriptorBufferInfo buffers[]{camera.descriptor(), objects.descriptor(), clip.descriptor()};
    constexpr uint32_t bindings[]{0, 1, 6};
    VkWriteDescriptorSet writes[3]{};
    for (size_t i = 0; i < std::size(writes); ++i) {
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = bindings[i],
                   .descriptorCount = 1, .descriptorType = i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER :
                                                                   VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                   .pBufferInfo = &buffers[i]};
    }
    vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
  }

  void record(VkCommandBuffer command, const FrameRecordParams& frame) {
    const auto extent = color.extent();
    gpu::RenderingTarget target{{color.imageViews().at(0), depth->view()}, extent.width, extent.height};
    SceneRasterPassClearValues clears{};
    clears.count = 2;
    clears.values[0].color = {{0.f, 0.f, 0.f, 1.f}};
    clears.values[1].depthStencil = {0.f, 0};
    const auto plan = buildSceneOpaqueDrawPlan({.draws = {.doubleSided = frame.draws.opaqueDoubleSidedDrawCommands}});
    const DebugOverlayRenderer draw;
    if (!recordSceneRasterPassCommands(command, {
            .renderPass = &pass, .framebuffer = &target, .extent = extent, .clearValues = clears, .plan = &plan,
            .geometry = {set, frame.scene.vertexSlice, frame.scene.indexSlice},
            .pipelines = {.noCull = pipeline}, .pipelineLayout = layout, .debugOverlay = &draw}))
      throw std::runtime_error("Could not record geometry capture");
    recordScreenshotCaptureCopy({command, color.image(0), readback->slice().buffer, extent, colorLayout});
  }
};
} // namespace

struct SceneRuntime::Impl {
  const std::thread::id owner = std::this_thread::get_id();
  const fs::path shaders;
  VulkanContext context;
  const gpu::VulkanDevice& gpu;
  VkPhysicalDeviceProperties properties{};
  VkDeviceSize maxBufferSize{};
  gpu::VulkanMemoryManager memory;
  Buffer camera, clip;
  std::unique_ptr<Geometry> geometry;
  std::unique_ptr<Targets> targets;
  CommandBufferManager commands;
  gpu::FrameSyncManager sync;
  FrameRecorder recorder;
  uint64_t frame{}, revision{}, generation{};
  bool failed{};

  Impl(const fs::path& directory, VkExtent2D extent, bool validation)
      : shaders(fs::absolute(directory)),
        context(VulkanContextInitializer({.enableValidationLayers = validation}).initialize({}, nullptr), validation),
        gpu(*context.result().deviceWrapper),
        memory(context.result().instance, gpu.physicalDevice(), gpu.device()),
        camera(memory, sizeof(gpu::CameraData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT),
        clip(memory, sizeof(gpu::SceneClipState), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT),
        commands(context.result().deviceWrapper, gpu.queueFamilyIndices().graphicsFamily.value()),
        sync(gpu.device(), 1, false) {
    VkPhysicalDeviceMaintenance4Properties maintenance{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
    VkPhysicalDeviceProperties2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &maintenance};
    vkGetPhysicalDeviceProperties2(gpu.physicalDevice(), &info);
    properties = info.properties;
    maxBufferSize = maintenance.maxBufferSize;
    const gpu::SceneClipState disabled{};
    clip.upload(&disabled);
    commands.allocate(1);
    sync.initialize();
    resize(extent);

    // G-buffer variant for object identity + reverse-Z depth. The external
    // consumer supplies neither a graph nor a command-recording callback.
    auto graph = recorder.graphBuilder();
    using Resource = RenderResourceId;
    using State = RenderResourceState;
    graph.addPass(RenderPassId::GBuffer, {}, [this](VkCommandBuffer cmd, const FrameRecordParams& p) {
      targets->record(cmd, p);
    });
    graph.setPassResourceAccess(RenderPassId::GBuffer,
        {Resource::SceneGeometry, Resource::CameraBuffer, Resource::ObjectBuffer}, {},
        {Resource::SceneColor, Resource::SceneDepth});
    graph.setPassResourceTransitions(RenderPassId::GBuffer,
        {{Resource::SceneColor, State::Undefined, State::ColorAttachment},
         {Resource::SceneDepth, State::Undefined, State::DepthStencilAttachment}});
    graph.compile();
  }

  ~Impl() {
    // Successful calls returned after the fence. A failed submit/wait may
    // leave an unsignalled fence, which must never be awaited during cleanup.
    if (failed) (void)vkDeviceWaitIdle(gpu.device());
  }

  void check() const {
    if (std::this_thread::get_id() != owner) throw std::logic_error("SceneRuntime must run on its owning thread");
    if (failed) throw std::logic_error("Recreate the runtime after a failed frame submission");
  }

  void resize(VkExtent2D extent) {
    check();
    if (targets && targets->color.extent().width == extent.width && targets->color.extent().height == extent.height)
      return;
    if (VkDeviceSize{extent.width} * extent.height > maxBufferSize / 4)
      throw std::invalid_argument("Offscreen capture extent exceeds the device's maximum readback buffer size");
    targets = std::make_unique<Targets>(gpu, memory, shaders, extent);
    ++generation;
  }
};

SceneRuntime::SceneRuntime(const fs::path& shaders, uint32_t width, uint32_t height, bool validation)
    : impl_(new Impl(shaders, {width, height}, validation)) {}

SceneRuntime::~SceneRuntime() { delete impl_; }

RuntimeDevice SceneRuntime::device() const {
  impl_->check();
  const auto& context = impl_->context.result();
  return {impl_->properties.deviceName, impl_->properties.driverVersion, context.debugMessenger != VK_NULL_HANDLE,
          context.surface != VK_NULL_HANDLE, impl_->gpu.presentQueue() != VK_NULL_HANDLE,
          impl_->targets->color.swapChain() != VK_NULL_HANDLE};
}

void SceneRuntime::resize(uint32_t width, uint32_t height) { impl_->resize({width, height}); }

void SceneRuntime::submit(std::span<const RuntimeMesh> meshes) {
  auto& r = *impl_;
  r.check();
  r.geometry = prepareScene(r.memory, meshes, r.revision + 1, r.properties.limits.maxStorageBufferRange, r.maxBufferSize);
  ++r.revision;
}

RuntimeFrame SceneRuntime::render(const RuntimeMatrix& viewProjection) {
  auto& r = *impl_;
  r.check();
  if (!r.geometry) throw std::logic_error("Submit a scene before rendering");
  checkFinite(viewProjection);
  auto& target = *r.targets;
  const auto extent = target.color.extent();
  const auto& geometry = *r.geometry;
  gpu::CameraData camera{};
  camera.viewProj = glm::make_mat4(viewProjection.data());
  r.camera.upload(&camera);
  target.bind(r.gpu.device(), r.camera, geometry.objects, r.clip);
  FrameRecordParams params{};
  params.runtime.sceneExtent = extent;
  params.scene.vertexSlice = geometry.vertices.slice();
  params.scene.indexSlice = geometry.indices.slice();
  params.scene.objectBuffer = geometry.objects.slice().buffer;
  params.scene.objectBufferSize = geometry.objects.slice().size;
  params.scene.objectDataRevision = r.revision;
  params.draws.opaqueDoubleSidedDrawCommands = &geometry.draws;
  params.draws.sourceRevision = r.revision;
  params.sceneExtraction = geometry.extraction;
  auto cmd = r.commands.buffer(0);
  requireVkSuccess(vkResetCommandBuffer(cmd, 0), "Reset geometry capture commands");
  r.recorder.record(cmd, params);
  r.failed = true;
  r.sync.resetFence(0);
  FrameSubmission{.commandBuffer = cmd}.submit(r.gpu.graphicsQueue(), r.sync.fence(0));
  r.sync.waitForFrame(0);
  r.failed = false;
  auto rgba = target.readback->pixels(target.color.imageFormat());
  return {extent.width, extent.height, ++r.frame, r.revision, r.generation, std::move(rgba)};
}
} // namespace container::renderer
