#include "Container/renderer/core/RendererFrontend.h"
#include "Container/renderer/core/IfcTerrainLayer.h"

#include "Container/app/AppConfig.h"
#include "Container/common/VulkanObjects.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/core/BopModelGeometry.h"
#include "Container/renderer/core/BopSilhouette.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderTechnique.h"
#include "Container/renderer/core/RendererBuildMetadata.h"
#include "Container/renderer/core/SceneDataCapture.h"
#include "Container/renderer/core/SensorCameraDataset.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/scene/GltfDeformationScene.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/robotics/BimSceneSourceManifest.h"
#include "Container/robotics/GltfSensorLabels.h"
#include "Container/robotics/RoboticsScene.h"
#include "Container/renderer/deferred/DeferredRasterResourceBridge.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/temporal/TemporalManager.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <format>
#include <glm/matrix.hpp>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>
#include <nlohmann/json.hpp>

namespace container::renderer {
namespace {

constexpr uint32_t kSceneDataGroupSize = 8;
using BenchmarkClock = std::chrono::steady_clock;

double milliseconds(BenchmarkClock::duration duration) {
  return std::chrono::duration<double, std::milli>(duration).count();
}

std::string_view opticalFlowDirectory(bool stereo, bool rightEye) {
  if (!stereo) return "flow";
  return rightEye ? "flow/right" : "flow/left";
}

nlohmann::json sensorOpticalFlowManifest(const robotics::SensorCameraPlayback& playback, bool gltf) {
  using Json = nlohmann::json;
  using Status = robotics::OpticalFlowStatus;
  const auto patterns = [](std::string_view folder) {
    return Json{{"pairImagePattern", std::format("{}/flow-%08d.exr", folder)},
                {"pairMetadataPattern", std::format("{}/flow-%08d.json", folder)}};
  };
  const auto sample = [](const robotics::SensorCameraFrame& frame) {
    return Json{{"sampleIndex", frame.sampleIndex}, {"tick", frame.tick}, {"seconds", frame.seconds}};
  };
  Json pairs = Json::array();
  for (size_t index = 1; index < playback.frames.size(); ++index) {
    const auto& from = playback.frames[index - 1];
    const auto& to = playback.frames[index];
    pairs.push_back({{"pairIndex", from.sampleIndex}, {"from", sample(from)}, {"to", sample(to)},
                     {"deltaTicks", to.tick - from.tick}});
  }
  Json flow{
      {"version", 1}, {"pairCount", pairs.size()}, {"pairs", std::move(pairs)},
      {"pixelOrigin", "top-left"}, {"pixelCenters", "i+0.5,j+0.5"},
      {"displacementConvention", "destination-minus-source-pixels"},
      {"imageAxes", "+X right, +Y down"},
      {"depthSource", "unmodified axial metres before depth noise and dropout"},
      {"timing", {{"ticksPerSecond", playback.schedule.ticksPerSecond()},
                  {"framesPerSecondMilliHz", playback.schedule.samplesPerSecondMilliHz()}}},
      {"pairingPolicy", "Consecutive captured samples from the same camera. Missing scheduled samples fail capture."},
      {"surfacePolicy", "Opaque and alpha-mask triangles with stable instance IDs"},
      {"transparencyPolicy", gltf ? "Active alpha-blended and transmissive surfaces are rejected"
                                    : "Blended BIM surfaces are excluded from flow depth and labels."},
      {"statusCodes", {{"valid", static_cast<uint32_t>(Status::Valid)},
                       {"background", static_cast<uint32_t>(Status::Background)},
                       {"outOfView", static_cast<uint32_t>(Status::OutOfView)},
                       {"occluded", static_cast<uint32_t>(Status::Occluded)},
                       {"missingDestinationDepth", static_cast<uint32_t>(Status::MissingDestinationDepth)},
                       {"unresolved", static_cast<uint32_t>(Status::Unresolved)},
                       {"invalidSourceDepth", static_cast<uint32_t>(Status::InvalidSourceDepth)}}}};
  if (playback.stereo) {
    flow["left"] = patterns(opticalFlowDirectory(true, false));
    flow["right"] = patterns(opticalFlowDirectory(true, true));
  } else {
    flow.update(patterns(opticalFlowDirectory(false, false)));
  }
  return flow;
}

constexpr std::string_view kBopGeometryDocument = "bop-geometry.json";

BopGeometry snapshotBopGeometry(const SceneController& scene, std::span<const gpu::GpuMaterial> materials,
                                std::span<const GltfSensorObjectLabel> labels) {
  std::vector<BopGeometryDraw> parts;
  for (const auto& draw : scene.opaqueDrawCommands()) {
    const auto instanceId = labels[draw.objectIndex].instanceId;
    if (!instanceId) continue;
    const auto& object = scene.objectData().at(draw.objectIndex);
    if (object.objectInfo.x >= materials.size())
      throw std::logic_error("BOP capture requires a resolved material for every annotated draw");
    if ((materials[object.objectInfo.x].flags & gpu::kObjectFlagAlphaMask) != 0)
      throw std::invalid_argument("BOP capture requires opaque annotated parts for geometric silhouettes");
    if (const auto* deformation = scene.deformationScene()) {
      const auto* range = deformation->drawRange(scene.canonicalNodeIndexForObject(draw.objectIndex));
      if (range && range->deformed())
        throw std::invalid_argument("BOP capture requires rigid annotated parts without skin or morph deformation");
    }
    if (draw.instanceCount != 1)
      throw std::logic_error("BOP capture requires a distinct object record for each annotated draw");
    parts.push_back({instanceId, draw.firstIndex, draw.indexCount, glm::dmat4(object.model),
                     (object.objectInfo.y & gpu::kObjectFlagDoubleSided) != 0});
  }
  return buildBopGeometry(scene.geometryVertices(), scene.geometryIndices(), parts);
}

void writeBopFrameMasks(const BopGeometry& geometry, const robotics::SensorCameraSettings& settings,
                        const robotics::SensorCameraFrame& frame, const std::filesystem::path& directory) {
  using Json = nlohmann::json;
  const auto publish = util::AtomicFilePublication::CreateNew;
  const auto cameraFromWorld = glm::inverse(frame.worldFromCamera);
  auto masks = Json::array();
  for (const auto& instance : geometry.instances) {
    const auto& model = geometry.models.at(instance.modelId - 1);
    const auto result = rasterizeBopSilhouette(model, settings, cameraFromWorld * instance.worldFromModel);
    const auto name = std::format("bop/mask-{:08}-{:010}.bin", frame.sampleIndex, instance.instanceId);
    util::writeFileAtomically(directory / name,
        {reinterpret_cast<const char*>(result.inFrameMask.data()), result.inFrameMask.size()}, publish);
    masks.push_back({{"instanceId", instance.instanceId}, {"mask", name},
                     {"pxCountAll", result.allPixels}, {"bboxObj", result.bbox}});
  }
  const Json metadata{{"sampleIndex", frame.sampleIndex}, {"masks", std::move(masks)}};
  util::writeFileAtomically(directory / std::format("bop/frame-{:08}.json", frame.sampleIndex),
                           metadata.dump(2) + '\n', publish);
}

struct SceneDataPushConstants {
  glm::mat4 inverseProjection;
  uint32_t width;
  uint32_t height;
  float depthScale;
  uint32_t bimSensor;
};
static_assert(offsetof(SceneDataPushConstants, width) == 64);
static_assert(offsetof(SceneDataPushConstants, height) == 68);

glm::dvec3 rendererFromRep103(glm::dvec3 axis) {
  return {-axis.y, axis.z, -axis.x};
}

glm::dmat4 rendererFromSensorFrame(const robotics::SensorCameraFrame& frame, double metersPerRendererUnit) {
  // Undo the REP-103 axes. Convert the camera origin to renderer units while
  // keeping a rigid basis for both the editor and sensor file export.
  glm::dmat4 rendererFromCamera(1.0);
  for (int axis = 0; axis < 3; ++axis)
    rendererFromCamera[axis] = glm::dvec4(rendererFromRep103(frame.worldFromCamera[axis]), 0.0);
  rendererFromCamera[3] = glm::dvec4(rendererFromRep103(frame.worldFromCamera[3]) / metersPerRendererUnit, 1.0);
  return rendererFromCamera;
}

bool sameCameraExtent(VkExtent2D a, VkExtent2D b) {
  return a.width == b.width && a.height == b.height;
}

bool fitsRendererTransform(const glm::dmat4& matrix) {
  for (glm::length_t col = 0; col < 4; ++col)
    for (glm::length_t row = 0; row < 4; ++row)
      if (!std::isfinite(matrix[col][row]) || std::abs(matrix[col][row]) > std::numeric_limits<float>::max())
        return false;
  return true;
}

std::vector<container::scene::SceneNodeLocalPose> planGltfSensorObjectPoses(
    const container::scene::SceneGraph& graph, uint32_t root,
    const robotics::GltfSensorObjectPoses& poses) {
  constexpr uint32_t missing = container::scene::SceneGraph::kInvalidNode;
  std::map<uint32_t, uint32_t> authoredTargets;
  for (const auto& pose : poses.targets)
    if (pose.nodeIndex) authoredTargets.emplace(*pose.nodeIndex, missing);
  if (!authoredTargets.empty()) {
    for (uint32_t id = 0; id < graph.nodeCount(); ++id) {
      const auto& node = *graph.getNode(id);
      if (node.sourceNodeIndex < 0) continue;
      const auto found = authoredTargets.find(static_cast<uint32_t>(node.sourceNodeIndex));
      if (found == authoredTargets.end() || !graph.isNodeEffectivelyVisible(id)) continue;
      if (found->second != missing)
        throw std::invalid_argument(std::format("Ambiguous glTF sensor pose target node {}", found->first));
      found->second = id;
    }
    for (const auto& [source, id] : authoredTargets)
      if (id == missing)
        throw std::invalid_argument(std::format("glTF sensor pose target node {} is absent or hidden in the active scene", source));
  }
  if (!graph.getNode(root) || graph.isNodeRetired(root))
    throw std::invalid_argument("glTF sensor pose requires a live assembly root");

  std::vector<bool> selected(graph.nodeCount());
  std::vector<uint32_t> targets;
  targets.reserve(poses.targets.size());
  for (const auto& pose : poses.targets) {
    const auto id = pose.nodeIndex ? authoredTargets.at(*pose.nodeIndex) : root;
    if (selected[id]) throw std::invalid_argument("Repeated glTF sensor pose target");
    selected[id] = true;
    targets.push_back(id);
  }
  for (const auto id : targets)
    for (auto parent = graph.getNode(id)->parent; parent != missing; parent = graph.getNode(parent)->parent)
      if (selected[parent]) throw std::invalid_argument("glTF sensor pose targets must not overlap in the scene hierarchy");

  const glm::dmat3 basis(rendererFromRep103({1., 0., 0.}), rendererFromRep103({0., 1., 0.}),
                        rendererFromRep103({0., 0., 1.}));
  std::vector<container::scene::SceneNodeLocalPose> updates;
  updates.reserve(targets.size());
  for (size_t index = 0; index < targets.size(); ++index) {
    const auto id = targets[index];
    const auto& node = *graph.getNode(id);
    const auto& pose = poses.targets[index].perturbation;
    const auto translation = rendererFromRep103(pose.position);
    const auto rotation = basis * glm::mat3_cast(pose.rotation) * glm::transpose(basis);
    if (translation == glm::dvec3(0.) && rotation == glm::dmat3(1.)) continue;

    // Rotating about the target's original world origin changes its linear
    // columns without rotating that origin. Then add the world translation.
    const glm::dmat4 world(node.worldTransform);
    glm::dmat4 posedWorld(rotation * glm::dmat3(world));
    posedWorld[3] = world[3] + glm::dvec4(translation, 0.0);
    const auto* parent = graph.getNode(node.parent);
    const glm::dmat4 parentWorld = parent ? glm::dmat4(parent->worldTransform) : glm::dmat4(1.0);
    if (glm::determinant(glm::dmat3(parentWorld)) == 0.0)
      throw std::invalid_argument("glTF sensor pose target has a singular parent transform");
    const glm::dmat4 local = glm::inverse(parentWorld) * posedWorld;
    if (!fitsRendererTransform(local))
      throw std::invalid_argument("glTF sensor pose exceeds renderer transform precision");
    updates.push_back({id, glm::mat4(local)});

    // Validate the actual float world transforms before changing the live graph.
    std::vector<std::pair<uint32_t, glm::mat4>> pending{{id, glm::mat4(parentWorld) * updates.back().localTransform}};
    while (!pending.empty()) {
      const auto [child, childWorld] = pending.back();
      pending.pop_back();
      if (!fitsRendererTransform(glm::dmat4(childWorld)))
        throw std::invalid_argument("glTF sensor pose would produce a non-finite world transform");
      for (const auto descendant : graph.getNode(child)->children)
        pending.emplace_back(descendant, childWorld * graph.getNode(descendant)->localTransform);
    }
  }
  return updates;
}

}  // namespace

const geometry::GltfSourceInventory& RendererFrontend::cameraGltfSource() const {
  const auto* scene = subs_.sceneManager.get();
  const auto* inventory = scene ? scene->projectSourceInventory() : nullptr;
  if (!inventory || scene->hasLinkedScene())
    throw std::runtime_error("A glTF dataset requires a directly loaded asset with retained source fingerprints");
  if (scene->selectedScene() > std::numeric_limits<uint32_t>::max())
    throw std::runtime_error("The glTF scene index exceeds the label identity range");
  return *inventory;
}

std::vector<std::optional<robotics::GltfSensorLabelIdentity>> RendererFrontend::cameraGltfObjectIdentities() const {
  const auto& controller = *subs_.sceneController;
  const auto count = controller.objectData().size();
  std::vector<std::optional<robotics::GltfSensorLabelIdentity>> identities(count);
  bool anyAuthoredSurface = false;
  for (uint32_t index = 0; index < count; ++index) {
    const auto graphNode = controller.canonicalNodeIndexForObject(index);
    const auto* node = sceneGraph_.getNode(graphNode);
    if (!node || !node->renderable || node->retired || !sceneGraph_.isNodeEffectivelyVisible(graphNode)) continue;
    const auto* owner = sceneGraph_.getNode(node->meshOwnerGraphNode);
    const auto sourceNode = owner ? owner->sourceNodeIndex : node->sourceNodeIndex;
    if (sourceNode < 0) continue;
    identities[index] = robotics::GltfSensorLabelIdentity{static_cast<uint32_t>(sourceNode),
        node->sourceInstanceIndex >= 0 ? std::optional{static_cast<uint32_t>(node->sourceInstanceIndex)}
                                       : std::nullopt};
    anyAuthoredSurface = true;
  }
  if (!anyAuthoredSurface)
    throw std::runtime_error("A glTF camera dataset requires visible authored geometry in the active scene");
  return identities;
}

void RendererFrontend::prepareSceneDataCapture(FrameRecordParams& frame,
                                              const glm::mat4& projection, VkExtent2D extent) {
  const bool sensorFrame = sensorCameraCapture_.requested.has_value();
  const bool gltfSensor = sensorFrame && svc_.config.sensorGltfLabels;
  const bool bimSensor = sensorFrame && !gltfSensor;
  const bool outdoorPlacement = cameraPlacementViewActive() && cameraPlacementPreview_.outdoor && !sensorFrame;
  if (frame.runtime.activeTechnique != RenderTechniqueId::DeferredRaster ||
      msaaSampleCount_ != VK_SAMPLE_COUNT_1_BIT || subs_.temporalManager->settings().enabled ||
      subs_.temporalManager->upscalingActive() ||
      extent.width != frame.runtime.sceneExtent.width || extent.height != frame.runtime.sceneExtent.height)
    throw std::runtime_error("Scene data requires Deferred raster, 1× MSAA and native resolution with TAA disabled");
  auto extension = container::util::pathToUtf8(
      container::util::pathFromUtf8(activePrimaryModelPath_).extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (!bimSensor && !outdoorPlacement && ((extension != ".gltf" && extension != ".glb") ||
      (subs_.bimManager && subs_.bimManager->hasScene()) || frame.debug.fullWireframe() ||
      frame.scene.diagCubeObjectIndex != std::numeric_limits<uint32_t>::max()))
    throw std::runtime_error("Scene data requires a filled primary glTF scene without auxiliary models");
  if (sensorFrame && (extent.width != svc_.config.sensorCameraPlayback->settings.width ||
                      extent.height != svc_.config.sensorCameraPlayback->settings.height))
    throw std::runtime_error("Camera dataset resolution changed during capture");
  if (bimSensor && (!subs_.bimManager || subs_.bimManager->metadataRevision() != sensorCameraCapture_.bimRevision))
    throw std::runtime_error("The BIM model changed during sensor camera capture");
  if (bimSensor && (svc_.config.sensorCameraPlayback->movingBim || sensorCameraCapture_.opticalFlow) &&
      subs_.bimManager->transformRevision() != sensorCameraCapture_.bimTransformRevision)
    throw std::runtime_error("The BIM placement changed before the scheduled sensor frame was recorded");
  if (gltfSensor && (sceneGraph_.identity() != sensorCameraCapture_.gltfGraphIdentity ||
      sceneGraph_.revision() != sensorCameraCapture_.gltfGraphRevision ||
      subs_.sceneController->objectDataRevision() != sensorCameraCapture_.gltfObjectRevision))
    throw std::runtime_error("The glTF scene changed during sensor camera capture");

  auto& capture = sceneDataCapture_;
  const auto device = svc_.ctx.deviceWrapper->device();
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(svc_.ctx.deviceWrapper->physicalDevice(), &properties);
  const VkDeviceSize pixelCount = VkDeviceSize{extent.width} * extent.height;
  if (pixelCount == 0 || pixelCount > properties.limits.maxStorageBufferRange / sizeof(SceneDataCapturePixel))
    throw std::runtime_error("Scene data capture exceeds the Vulkan storage buffer size limit");
  const auto byteCount = pixelCount * sizeof(SceneDataCapturePixel);

  const std::array views{
      deferredRasterImageView(frame, DeferredRasterImageId::DepthSamplingView),
      deferredRasterImageView(frame, DeferredRasterImageId::Normal),
      deferredRasterImageView(frame, DeferredRasterImageId::PickId)};
  if (views[0] == VK_NULL_HANDLE || views[1] == VK_NULL_HANDLE || views[2] == VK_NULL_HANDLE)
    throw std::runtime_error("Scene data capture could not access the Deferred G-buffer");

  if (!capture.pipeline) {
    try {
      const auto image = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      const auto compute = VK_SHADER_STAGE_COMPUTE_BIT;
      capture.descriptorLayout = svc_.pipelineManager.createDescriptorSetLayout({
          {0, image, 1, compute, nullptr}, {1, image, 1, compute, nullptr},
          {2, image, 1, compute, nullptr}, {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, compute, nullptr}}, {});
      capture.pipelineLayout = svc_.pipelineManager.createPipelineLayout(
          {capture.descriptorLayout}, {{compute, 0, sizeof(SceneDataPushConstants)}});
      capture.pipeline = svc_.pipelineManager.createComputePipeline(
          container::util::executableDirectory() / "spv_shaders" / "scene_data_capture.comp.spv",
          capture.pipelineLayout, "scene-data-capture");
      const uint32_t slotCount = svc_.config.maxFramesInFlight;
      capture.descriptorPool = svc_.pipelineManager.createDescriptorPool(
          {{image, 3 * slotCount}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, slotCount}}, slotCount);
      std::vector<VkDescriptorSetLayout> layouts(slotCount, capture.descriptorLayout);
      std::vector<VkDescriptorSet> sets(slotCount);
      VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocation.descriptorPool = capture.descriptorPool;
      allocation.descriptorSetCount = slotCount;
      allocation.pSetLayouts = layouts.data();
      if (vkAllocateDescriptorSets(device, &allocation, sets.data()) != VK_SUCCESS)
        throw std::runtime_error("Failed to allocate scene data capture descriptor sets");
      capture.slots.resize(slotCount);
      for (uint32_t slotIndex = 0; slotIndex < slotCount; ++slotIndex)
        capture.slots[slotIndex].descriptorSet = sets[slotIndex];
    } catch (...) {
      destroySceneDataCapture();
      throw;
    }
  }

  const uint32_t frameSlot = frame.runtime.frameSlot;
  if (sensorFrame && sensorCameraCapture_.benchmark)
    frame.screenshot.sensorTimestamps = {sensorCameraCapture_.benchmark->queryPool,
                                         frameSlot * FrameSensorTimestamps::Count};
  auto& slot = capture.slots.at(frameSlot);
  slot.recorded = false;
  auto& readback = slot.readback;
  if (!readback.readbackBuffer.buffer || readback.readbackSize != byteCount) {
    auto replacement = svc_.allocationManager.createBuffer(
        byteCount, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT);
    if (readback.readbackBuffer.buffer)
      svc_.allocationManager.destroyBuffer(readback.readbackBuffer);
    readback.readbackBuffer = replacement;
    readback.readbackSize = byteCount;
  }
  readback.extent = extent;

  const std::array<VkDescriptorImageInfo, 3> images{{
      {VK_NULL_HANDLE, views[0], VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL},
      {VK_NULL_HANDLE, views[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {VK_NULL_HANDLE, views[2], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}}};
  const VkDescriptorBufferInfo output{readback.readbackBuffer.buffer, 0, byteCount};
  std::array<VkWriteDescriptorSet, 4> writes{};
  for (uint32_t binding = 0; binding < writes.size(); ++binding) {
    auto& write = writes[binding];
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = slot.descriptorSet;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    if (binding < images.size()) {
      write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      write.pImageInfo = &images[binding];
    } else {
      write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      write.pBufferInfo = &output;
    }
  }
  vkUpdateDescriptorSets(device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
  const auto depthScale = sensorFrame ? static_cast<float>(sensorCameraCapture_.metersPerRendererUnit) :
      outdoorPlacement ? static_cast<float>(bimViewpointMetresPerRendererUnit()) : 1.0f;
  const SceneDataPushConstants push{glm::inverse(projection), extent.width, extent.height, depthScale,
                                    outdoorPlacement ? 2u : bimSensor ? 1u : 0u};
  frame.services.sceneDataCapture = [this, push, frameSlot](VkCommandBuffer command, const FrameRecordParams&) {
    auto& state = sceneDataCapture_;
    auto& frameData = state.slots[frameSlot];
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, state.pipelineLayout,
                            0, 1, &frameData.descriptorSet, 0, nullptr);
    vkCmdPushConstants(command, state.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(command, (push.width + kSceneDataGroupSize - 1) / kSceneDataGroupSize,
                  (push.height + kSceneDataGroupSize - 1) / kSceneDataGroupSize, 1);
    VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = frameData.readback.readbackBuffer.buffer;
    barrier.size = frameData.readback.readbackSize;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.bufferMemoryBarrierCount = 1;
    dependency.pBufferMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(command, &dependency);
    frameData.recorded = true;
  };
}

void RendererFrontend::writeSceneDataCapture(uint32_t frameSlot) {
  const auto& slot = sceneDataCapture_.slots.at(frameSlot);
  const auto& readback = slot.readback;
  if (!slot.recorded)
    throw std::runtime_error("The Deferred G-buffer did not record scene data for this frame");
  const auto& buffer = readback.readbackBuffer;
  // The screenshot fence has completed both the data pass and the RGB readback.
  const auto* pixels = static_cast<const SceneDataCapturePixel*>(buffer.allocation_info.pMappedData);
  if (!pixels || vmaInvalidateAllocation(svc_.allocationManager.memoryManager()->allocator(),
          buffer.allocation, 0, readback.readbackSize) != VK_SUCCESS)
    throw std::runtime_error("Failed to read the scene data capture buffer");
  const auto encoded = encodeSceneDataCapture(
      {pixels, size_t(readback.extent.width) * readback.extent.height},
      readback.extent.width, readback.extent.height, subs_.sceneController->rasterObjectNodeIndices(), sceneGraph_);
  container::util::writeFileAtomically(sceneDataExrPath(screenshot_.outputPath), encoded.exrBytes());
  container::util::writeFileAtomically(sceneDataLookupPath(screenshot_.outputPath), encoded.lookupJson);
}

void RendererFrontend::destroySceneDataCapture() {
  auto& capture = sceneDataCapture_;
  svc_.pipelineManager.destroyDescriptorPool(capture.descriptorPool);
  svc_.pipelineManager.destroyPipeline(capture.pipeline);
  svc_.pipelineManager.destroyPipelineLayout(capture.pipelineLayout);
  svc_.pipelineManager.destroyDescriptorSetLayout(capture.descriptorLayout);
  for (auto& slot : capture.slots)
    if (slot.readback.readbackBuffer.buffer)
      svc_.allocationManager.destroyBuffer(slot.readback.readbackBuffer);
  if (auto& benchmark = sensorCameraCapture_.benchmark; benchmark && benchmark->queryPool) {
    destroyOwnedQueryPool(svc_.ctx.deviceWrapper->device(), benchmark->queryPool, nullptr);
    benchmark->queryPool = VK_NULL_HANDLE;
  }
  capture = {};
}

void RendererFrontend::initializeSensorCameraBenchmark() {
  auto& benchmark = sensorCameraCapture_.benchmark.emplace();
  benchmark.samples.reserve(svc_.config.sensorCameraPlayback->frames.size());
  sampleSensorCameraBenchmarkMemory(benchmark);
  const auto& device = *svc_.ctx.deviceWrapper;
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(device.physicalDevice(), &properties);
  const auto graphicsFamily = device.queueFamilyIndices().graphicsFamily.value();
  uint32_t familyCount = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(device.physicalDevice(), &familyCount, nullptr);
  std::vector<VkQueueFamilyProperties> families(familyCount);
  vkGetPhysicalDeviceQueueFamilyProperties(device.physicalDevice(), &familyCount, families.data());
  if (graphicsFamily >= familyCount || families[graphicsFamily].timestampValidBits == 0 ||
      !std::isfinite(properties.limits.timestampPeriod) || properties.limits.timestampPeriod <= 0)
    return;
  benchmark.timestampValidBits = families[graphicsFamily].timestampValidBits;
  benchmark.timestampPeriodNs = properties.limits.timestampPeriod;
  VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
  info.queryType = VK_QUERY_TYPE_TIMESTAMP;
  info.queryCount = svc_.config.maxFramesInFlight * FrameSensorTimestamps::Count;
  if (createOwnedQueryPool(device.device(), &info, nullptr, &benchmark.queryPool) != VK_SUCCESS) {
    benchmark.queryPool = VK_NULL_HANDLE;
    benchmark.timestampStatus = "could not create camera benchmark timestamp queries";
    return;
  }
  benchmark.timestampStatus = "using camera render and readback timestamps";
}

void RendererFrontend::sampleSensorCameraBenchmarkMemory(SensorCameraBenchmark& benchmark) const {
  const auto allocator = svc_.allocationManager.memoryManager()->allocator();
  std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> heaps{};
  vmaGetHeapBudgets(allocator, heaps.data());
  const VkPhysicalDeviceMemoryProperties* memory = nullptr;
  vmaGetMemoryProperties(allocator, &memory);
  SensorCameraBenchmark::Memory sample{};
  for (uint32_t heap = 0; heap < memory->memoryHeapCount; ++heap) {
    const auto bytes = heaps[heap].statistics.allocationBytes;
    sample.allocationBytes += bytes;
    if (memory->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
      sample.deviceLocalBytes += bytes;
  }
  benchmark.latestMemory = sample;
  benchmark.peakMemory.allocationBytes = std::max(benchmark.peakMemory.allocationBytes, sample.allocationBytes);
  benchmark.peakMemory.deviceLocalBytes = std::max(benchmark.peakMemory.deviceLocalBytes, sample.deviceLocalBytes);
  ++benchmark.memorySampleCount;
}

void RendererFrontend::prepareGltfSensorScene() {
  // Resolve the startup scene and variant before fingerprinting its draw
  // table. Geometry publication invalidates the object cache during loading.
  updateGltfSceneState();
  updateMaterialVariantState();
  updateGltfDeformation();
  refreshSceneObjectData();
  syncSceneProviders();
}

void RendererFrontend::writeGltfSensorLabelTemplate(const std::filesystem::path& destination) {
  prepareGltfSensorScene();
  const auto& scene = *subs_.sceneManager;
  const auto& source = cameraGltfSource();
  auto objects = cameraGltfObjectIdentities();
  std::ranges::sort(objects);
  objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
  robotics::GltfSensorLabelMap labels{
      .source = source,
      .metersPerSourceUnit = scene.importScale(),
      .sceneIndex = static_cast<uint32_t>(scene.selectedScene()),
      .classes = {{1, "part"}}};
  for (const auto& object : objects) {
    if (object)
      labels.instances.push_back({*object, static_cast<uint32_t>(labels.instances.size() + 1), 1});
  }
  const auto target = std::filesystem::absolute(destination).lexically_normal();
  const auto document = robotics::serializeGltfSensorLabelManifest(labels);
  std::filesystem::create_directories(target.parent_path());
  container::util::writeFileAtomically(target, document, container::util::AtomicFilePublication::CreateNew);
}

void RendererFrontend::beginSensorCameraCapture(const std::filesystem::path& directory) {
  auto& capture = sensorCameraCapture_;
  if (!svc_.config.sensorCameraPlayback || !capture.directory.empty())
    throw std::logic_error("Sensor camera playback is unavailable or has already started");
  const auto& playback = *svc_.config.sensorCameraPlayback;
  if (playback.frames.empty())
    throw std::invalid_argument("Sensor camera playback requires a nonempty frame schedule");
  if (playback.stereo && !svc_.config.sensorBenchmarkPath.empty())
    throw std::invalid_argument("Sensor camera benchmark requires single-camera playback");
  if (playback.bop && (!svc_.config.sensorGltfLabels || !svc_.config.sensorBenchmarkPath.empty()))
    throw std::invalid_argument("BOP capture requires labelled glTF parts and a recording without --sensor-benchmark");
  if (playback.opticalFlow) {
    if (!svc_.config.sensorBenchmarkPath.empty())
      throw std::invalid_argument("Sensor camera benchmark does not include optical flow export");
    capture.opticalFlow.emplace();
  }
  std::string labelManifest;
  if (const auto& gltfLabels = svc_.config.sensorGltfLabels) {
    if (playback.movingBim)
      throw std::invalid_argument("Moving BIM sensor replay requires an IFC model");
    prepareGltfSensorScene();
    const auto& scene = *subs_.sceneManager;
    const auto& controller = *subs_.sceneController;
    const auto& inventory = cameraGltfSource();
    robotics::validateGltfSensorLabelsSource(*gltfLabels, inventory, scene.importScale(),
                                            static_cast<uint32_t>(scene.selectedScene()));
    if (const auto& poses = svc_.config.sensorGltfObjectPoses) {
      const auto updates = planGltfSensorObjectPoses(sceneGraph_, sceneState_.rootNode, *poses);
      if (gltfAnimationGraphIdentity_ != sceneGraph_.identity()) resetGltfAnimation();
      pauseGltfInteractivity();
      if (!updates.empty()) {
        for (const auto& update : updates)
          sceneGraph_.setLocalTransform(update.node, update.localTransform);
        sceneGraph_.updateWorldTransforms();
        publishSceneEdit();
        updateGltfDeformation();
      }
    }
    if (scene.gaussianSplatAsset())
      throw std::runtime_error("A glTF camera dataset requires opaque and alpha-mask triangle surfaces");
    if (!controller.transparentDrawCommands().empty())
      throw std::runtime_error("A glTF camera dataset does not support active alpha-blended or transmissive surfaces");
    const auto objects = cameraGltfObjectIdentities();
    capture.gltfLabels.resize(objects.size());
    std::vector<bool> seen(gltfLabels->instances.size());
    for (size_t index = 0; index < objects.size(); ++index) {
      if (!objects[index]) continue;
      if (const auto* instance = robotics::findGltfSensorInstance(*gltfLabels, *objects[index])) {
        capture.gltfLabels[index] = {instance->instanceId, instance->semanticId};
        seen[static_cast<size_t>(instance - gltfLabels->instances.data())] = true;
      }
    }
    for (size_t index = 0; index < seen.size(); ++index) {
      if (seen[index]) continue;
      const auto source = gltfLabels->instances[index].source;
      throw std::runtime_error(std::format("glTF sensor label for node {}{} has no visible drawable in the active scene",
          source.nodeIndex, source.instanceIndex ? std::format(" instance {}", *source.instanceIndex) : ""));
    }
    if (playback.bop) {
      auto geometry = snapshotBopGeometry(controller, scene.gpuMaterialData(), capture.gltfLabels);
      if (geometry.instances.empty() || geometry.instances.size() != gltfLabels->instances.size())
        throw std::runtime_error("BOP capture requires geometry for every annotated glTF instance");
      writeBopGeometry(geometry, directory);
      capture.bopGeometry = std::make_shared<const BopGeometry>(std::move(geometry));
    }
    // The glTF scene root already applies import-scale in metres. The camera
    // pose and axial depth therefore use a one-to-one renderer metre scale.
    capture.gltfGraphIdentity = sceneGraph_.identity();
    capture.gltfGraphRevision = sceneGraph_.revision();
    capture.gltfObjectRevision = controller.objectDataRevision();
    labelManifest = robotics::serializeGltfSensorLabelManifest(*gltfLabels);
  } else {
    const auto* bim = subs_.bimManager.get();
    const auto* labels = bim ? bim->sensorLabels() : nullptr;
    if (!labels || !labels->metersPerRendererUnit)
      throw std::runtime_error("Sensor camera capture requires BIM length units or --sensor-meters-per-renderer-unit");
    if (!labels->sceneSource)
      throw std::runtime_error("Sensor camera capture requires BIM source fingerprints");
    if (bim->objectData().empty())
      throw std::runtime_error("Sensor camera capture requires drawable BIM objects");
    capture.labels.resize(bim->objectData().size());
    for (uint32_t index = 0; index < capture.labels.size(); ++index) {
      const auto metadata = bim->metadataForObject(index);
      if (metadata && metadata->sourceElementIndex < labels->elements.size())
        capture.labels[index] = labels->elements[metadata->sourceElementIndex];
    }
    capture.metersPerRendererUnit = *labels->metersPerRendererUnit;
    capture.sceneSource = *labels->sceneSource;
    capture.bimRevision = bim->metadataRevision();
    capture.bimTransformRevision = bim->transformRevision();
    if (playback.movingBim)
      bindSensorMovingBim(*bim, *labels);
    labelManifest = robotics::serializeBimSensorLabelManifest(*labels);
  }
  if (const auto& appearance = playback.settings.appearance)
    capture.lighting = robotics::sampleSensorLighting(*appearance);
  const auto depthScale = static_cast<float>(capture.metersPerRendererUnit);
  if (!std::isfinite(depthScale) || depthScale <= 0.0f)
    throw std::runtime_error("The metric scale cannot be represented in the camera pass");
  capture.inFlight.resize(svc_.config.maxFramesInFlight);
  capture.directory = directory;
  if (playback.stereo) {
    if (!std::filesystem::create_directory(directory / "left") ||
        !std::filesystem::create_directory(directory / "right"))
      throw std::runtime_error("Could not create fresh stereo camera output directories");
  }
  if (capture.opticalFlow) {
    const auto createFlowDirectory = [&](bool rightEye) {
      if (!std::filesystem::create_directories(directory / opticalFlowDirectory(playback.stereo.has_value(), rightEye)))
        throw std::runtime_error("Could not create a fresh optical flow output directory");
    };
    createFlowDirectory(false);
    if (playback.stereo) createFlowDirectory(true);
  }
  if (!svc_.config.sensorBenchmarkPath.empty())
    initializeSensorCameraBenchmark();
  container::util::writeFileAtomically(directory / "labels.json", labelManifest,
      container::util::AtomicFilePublication::CreateNew);
}

void RendererFrontend::bindSensorMovingBim(const BimManager& bim, const robotics::BimSensorLabelMap& labels) {
  const auto& moving = *svc_.config.sensorCameraPlayback->movingBim;
  auto& capture = sensorCameraCapture_;
  if (labels.sourceNamespace != moving.sourceNamespace)
    throw std::invalid_argument("The active BIM namespace differs from the moving sensor recording");
  const auto actualScale = capture.sceneSource.metersPerUnscaledRendererUnit;
  const auto expectedScale = moving.sceneSource.metersPerUnscaledRendererUnit;
  if (capture.sceneSource.layers != moving.sceneSource.layers ||
      std::abs(actualScale - expectedScale) > 1e-6 * std::max(actualScale, expectedScale))
    throw std::invalid_argument("The active BIM source fingerprints or physical scale differ from the moving sensor recording");

  std::map<std::string_view, size_t, std::less<>> requested;
  for (size_t entity = 0; entity < moving.entityIds.size(); ++entity) {
    if (!requested.emplace(moving.entityIds[entity], entity).second)
      throw std::invalid_argument("Duplicate entity in moving BIM sensor recording: " + moving.entityIds[entity]);
  }
  std::map<uint32_t, size_t> byInstance;
  std::vector<bool> matched(moving.entityIds.size());
  if (capture.opticalFlow)
    capture.opticalFlow->movingBimInstanceIds.resize(moving.entityIds.size());
  for (const auto& instance : labels.instances) {
    const auto found = requested.find(instance.entityId);
    if (found == requested.end()) continue;
    const auto entity = found->second;
    const auto type = std::ranges::find(labels.classes, instance.semanticId, &robotics::BimSensorClass::semanticId);
    if (!instance.instanceId || matched[entity] || !byInstance.emplace(instance.instanceId, entity).second ||
        type == labels.classes.end() || (type->ifcClass != "IFCDOOR" && type->ifcClass != "IFCDOORSTANDARDCASE"))
      throw std::invalid_argument("Moving BIM sensor replay requires an unambiguous IFC door label: " + instance.entityId);
    matched[entity] = true;
    if (capture.opticalFlow)
      capture.opticalFlow->movingBimInstanceIds[entity] = instance.instanceId;
  }

  capture.movingBimAuthored.resize(moving.entityIds.size());
  std::vector<bool> hasOpaqueMesh(moving.entityIds.size());
  std::vector<uint32_t> products(moving.entityIds.size());
  std::map<uint32_t, size_t> productOwners;
  for (uint32_t object = 0; object < capture.labels.size(); ++object) {
    const auto found = byInstance.find(capture.labels[object].instanceId);
    if (found == byInstance.end()) continue;
    const auto entity = found->second;
    const auto metadata = bim.metadataForObject(object);
    if (!metadata || !metadata->productIdentityId || metadata->geometryKind != BimGeometryKind::Mesh ||
        (products[entity] && products[entity] != metadata->productIdentityId))
      throw std::invalid_argument("Mixed or ambiguous geometry for moving IFC door: " + moving.entityIds[entity]);
    products[entity] = metadata->productIdentityId;
    const auto [owner, inserted] = productOwners.try_emplace(metadata->productIdentityId, entity);
    if (!inserted && owner->second != entity)
      throw std::invalid_argument("Conflicting occurrence labels for moving IFC door: " + moving.entityIds[entity]);
    if (!metadata->transparent) hasOpaqueMesh[entity] = true;
    capture.movingBimAuthored[entity].push_back({object, bim.objectData()[object].model});
  }
  for (size_t entity = 0; entity < moving.entityIds.size(); ++entity) {
    if (!matched[entity] || !hasOpaqueMesh[entity])
      throw std::invalid_argument("Moving IFC door has no drawable opaque camera evidence: " + moving.entityIds[entity]);
  }
}

void RendererFrontend::applySensorMovingBim(uint64_t tick) {
  auto& capture = sensorCameraCapture_;
  const auto& moving = *svc_.config.sensorCameraPlayback->movingBim;
  auto* bim = subs_.bimManager.get();
  if (!bim || bim->metadataRevision() != capture.bimRevision ||
      bim->transformRevision() != capture.bimTransformRevision)
    throw std::runtime_error("The BIM model or its placement changed during moving sensor replay");
  const auto& poses = moving.tickDeltas.at(tick);
  if (poses.size() != capture.movingBimAuthored.size())
    throw std::logic_error("Moving BIM sensor replay has no complete state for the requested tick");

  const auto worldFromRenderer = robotics::rendererToRosTransform(capture.metersPerRendererUnit);
  const auto rendererFromWorld = glm::inverse(worldFromRenderer);
  std::vector<container::gpu::ObjectTransformUpdate> updates;
  for (size_t entity = 0; entity < poses.size(); ++entity) {
    const auto delta = rendererFromWorld * poses[entity] * worldFromRenderer;
    for (const auto& authored : capture.movingBimAuthored[entity]) {
      const auto model = delta * glm::dmat4(authored.model);
      if (!fitsRendererTransform(model))
        throw std::invalid_argument("Moving IFC door transform exceeds renderer range: " + moving.entityIds[entity]);
      const glm::mat4 converted(model);
      if (converted != bim->objectData()[authored.objectIndex].model)
        updates.push_back({authored.objectIndex, converted});
    }
  }
  if (updates.empty()) return;
  if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
  if (bim->setObjectTransforms(updates)) {
    capture.movingBimChanged = true;
    capture.bimTransformRevision = bim->transformRevision();
    syncSceneProviders();
  }
}

void RendererFrontend::restoreSensorCameraModel() {
  auto& capture = sensorCameraCapture_;
  auto* bim = subs_.bimManager.get();
  if (capture.movingBimChanged && bim && bim->metadataRevision() == capture.bimRevision) {
    std::vector<container::gpu::ObjectTransformUpdate> updates;
    for (const auto& authored : capture.movingBimAuthored)
      updates.insert(updates.end(), authored.begin(), authored.end());
    // This restores CPU scene rows. Submitted frames retain their own object
    // buffers, so recovery does not wait on a fence reset by a failed submit.
    if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
    if (bim->setObjectTransforms(updates)) syncSceneProviders();
  }
  capture.movingBimChanged = false;
  capture.movingBimAuthored.clear();
}

void RendererFrontend::requestSensorCameraFrame(
    const container::robotics::SensorCameraFrame& frame, SensorCameraEye eye) {
  auto& capture = sensorCameraCapture_;
  if (capture.directory.empty() || capture.requested || screenshot_.pending)
    throw std::logic_error("Sensor capture has no session or already has a pending frame");

  const auto& playback = *svc_.config.sensorCameraPlayback;
  if (eye == SensorCameraEye::Right && !playback.stereo)
    throw std::logic_error("Right camera requires stereo playback");
  if (playback.movingBim)
    applySensorMovingBim(frame.tick);
  const auto& settings = eye == SensorCameraEye::Right ? playback.stereo->right : playback.settings;
  capture.camera = calibratedRenderCamera(settings,
      rendererFromSensorFrame(frame, capture.metersPerRendererUnit), capture.metersPerRendererUnit);
  capture.requested = SensorCameraObservation{frame, eye};
  screenshot_.sceneLinear = true;
  screenshot_.pending = true;
}

void RendererFrontend::validateCameraPlacementView(VkExtent2D extent, bool outdoor) const {
  if (svc_.config.sensorCameraPlayback)
    throw std::runtime_error("Finish the sensor dataset capture before previewing a candidate camera");
  if (!extent.width || !extent.height || !sameCameraExtent(extent, svc_.swapChainManager.extent()) ||
      !sameCameraExtent(extent, sceneRenderExtent()))
    throw std::runtime_error("The camera calibration must match the current framebuffer size");
  const auto* gui = subs_.guiManager.get();
  if (!subs_.activeTechnique || subs_.activeTechnique->id() != RenderTechniqueId::DeferredRaster ||
      msaaSampleCount_ != VK_SAMPLE_COUNT_1_BIT || !subs_.temporalManager ||
      subs_.temporalManager->settings().enabled || subs_.temporalManager->upscalingActive() ||
      (gui && gui->gBufferViewMode() != ui::GBufferViewMode::Lit))
    throw std::runtime_error("Camera placement requires Lit Deferred raster, 1x MSAA and native resolution with TAA disabled");
  if (outdoor) {
    if (!subs_.bimManager || !subs_.bimManager->hasScene() ||
        !subs_.bimManager->modelMetersPerRendererUnit())
      throw std::runtime_error("BIM camera placement requires metric model geometry");
  } else {
    (void)cameraGltfSource();
    if ((subs_.bimManager && subs_.bimManager->hasScene()) || subs_.sceneManager->gaussianSplatAsset() ||
        !subs_.sceneController->transparentDrawCommands().empty())
      throw std::runtime_error("Camera placement requires a primary glTF scene with opaque or alpha-masked triangles");
  }
  glm::vec4 sectionPlane{};
  if (effectiveSceneBoxClip().boxClipEnabled != 0u || effectiveSectionPlaneEquation(sectionPlane) ||
      debugState_.freezeCulling ||
      (gui && (gui->freezeCullingRequested() || gui->showNormalDiagCube() ||
               (gui->wireframeSettings().enabled && gui->wireframeSettings().mode == ui::WireframeMode::Full))))
    throw std::runtime_error("Resume culling and clear section, box clipping, and geometry debug views before camera placement");
}

void RendererFrontend::setCameraPlacementView(const robotics::SensorCameraSettings& settings,
                                               const robotics::SensorCameraFrame& frame, bool outdoor) {
  const VkExtent2D extent{settings.width, settings.height};
  validateCameraPlacementView(extent, outdoor);
  const auto& lens = settings.distortion;
  const auto& appearance = settings.appearance;
  if ((lens && (lens->k1 || lens->k2 || lens->k3 || lens->p1 || lens->p2)) ||
      (appearance && (appearance->lightingVariation || appearance->materialVariation)) ||
      settings.depthNoiseStdDevMeters || settings.depthDropoutProbability || settings.rgbNoiseStdDevLinear)
    throw std::invalid_argument("Camera placement preview requires pinhole calibration with unmodified RGB and depth samples");
  robotics::validateSensorCameraFrame(frame);
  const auto scale = outdoor ? bimViewpointMetresPerRendererUnit() : 1.0;
  auto camera = calibratedRenderCamera(settings, rendererFromSensorFrame(frame, scale), scale);
  clearCameraPlacementView();
  cameraPlacementPreview_.camera = std::move(camera);
  cameraPlacementPreview_.extent = extent;
  cameraPlacementPreview_.graphIdentity = sceneGraph_.identity();
  cameraPlacementPreview_.outdoor = outdoor;
}

void RendererFrontend::clearCameraPlacementView() {
  auto& preview = cameraPlacementPreview_;
  ++preview.generation;
  preview.camera.reset();
  preview.requested = {};
  preview.inFlight.reset();
  preview.modelOnlyFilter.reset();
  preview.outdoor = false;
}

BimDrawFilter RendererFrontend::cameraPlacementBimFilter() const {
  auto filter = currentBimDrawFilter();
  if (!filter.isolateSelection && !filter.hideSelection &&
      !(filter.drawBudgetEnabled && filter.drawBudgetMaxObjects != 0))
    filter.selectedObjectIndex = std::numeric_limits<uint32_t>::max();
  return filter;
}

void RendererFrontend::requestCameraPlacementReadback(const robotics::SensorCameraSettings& settings,
                                                       const robotics::SensorCameraFrame& frame,
                                                       CameraPlacementReadback callback,
                                                       const BimDrawFilter* outdoorFilter) {
  if (!callback)
    throw std::invalid_argument("Camera placement readback requires a receiver");
  setCameraPlacementView(settings, frame, outdoorFilter != nullptr);
  if (outdoorFilter) {
    const auto& manager = *subs_.bimManager;
    auto filter = *outdoorFilter;
    auto modelOnly = std::make_shared<std::vector<uint8_t>>(manager.objectData().size(), 0);
    for (const auto& metadata : manager.elementMetadata()) {
      if (metadata.objectIndex < modelOnly->size() &&
          IfcTerrainLayerKey(metadata.sourceId).empty() &&
          bimComponentVisible(filter.componentVisibility, metadata.objectIndex))
        (*modelOnly)[metadata.objectIndex] = 1;
    }
    filter.componentVisibility = std::move(modelOnly);
    cameraPlacementPreview_.modelOnlyFilter = std::make_shared<const BimDrawFilter>(std::move(filter));
  }
  cameraPlacementPreview_.requested = std::move(callback);
}

void RendererFrontend::failCameraPlacementView(std::string_view error) {
  auto pending = std::move(cameraPlacementPreview_.requested);
  auto inFlight = std::move(cameraPlacementPreview_.inFlight);
  clearCameraPlacementView();
  if (pending) pending({}, error);
  if (inFlight) inFlight->callback({}, error);
}

void RendererFrontend::updateCameraPlacementView() {
  if (!cameraPlacementViewActive()) return;
  try {
    if (cameraPlacementPreview_.graphIdentity != sceneGraph_.identity())
      throw std::runtime_error("The active scene changed during camera placement");
    validateCameraPlacementView(cameraPlacementPreview_.extent, cameraPlacementPreview_.outdoor);
  } catch (const std::exception& error) {
    failCameraPlacementView(error.what());
  }
}

std::optional<RendererFrontend::CameraPlacementFrameStamp> RendererFrontend::prepareCameraPlacementReadback(
    FrameRecordParams& frame, const glm::mat4& projection) {
  const auto& preview = cameraPlacementPreview_;
  if (!preview.requested || frame.screenshot.enabled) return std::nullopt;
  try {
    validateCameraPlacementView(preview.extent, preview.outdoor);
    prepareSceneDataCapture(frame, projection, preview.extent);
  } catch (const std::exception& error) {
    failCameraPlacementView(error.what());
    return std::nullopt;
  }
  return CameraPlacementFrameStamp{preview.extent, preview.generation, sceneGraph_.identity(),
                                   sceneGraph_.revision(), subs_.sceneController->objectDataRevision()};
}

void RendererFrontend::submitCameraPlacementReadback(uint32_t frameSlot, const CameraPlacementFrameStamp& stamp) {
  auto& preview = cameraPlacementPreview_;
  // Editor controls run during command recording. A newer camera may replace
  // or cancel this request before the previously recorded submission arrives.
  if (!preview.requested || preview.generation != stamp.generation) return;
  auto callback = std::exchange(preview.requested, {});
  preview.modelOnlyFilter.reset();
  if (!sceneDataCapture_.slots.at(frameSlot).recorded) {
    callback({}, "The Deferred G-buffer was inactive for this camera view");
    return;
  }
  preview.inFlight.emplace(CameraPlacementReadbackFlight{stamp, std::move(callback), frameSlot});
}

void RendererFrontend::retireCameraPlacementReadback(uint32_t frameSlot) {
  auto& preview = cameraPlacementPreview_;
  if (!preview.inFlight || preview.inFlight->frameSlot != frameSlot) return;
  auto completed = std::exchange(preview.inFlight, {});
  const auto& stamp = completed->stamp;
  auto& callback = completed->callback;
  if (stamp.graphIdentity != sceneGraph_.identity() || stamp.graphRevision != sceneGraph_.revision() ||
      stamp.objectRevision != subs_.sceneController->objectDataRevision()) {
    callback({}, "The scene changed before camera visibility data became available");
    return;
  }
  const auto& readback = sceneDataCapture_.slots.at(frameSlot).readback;
  const auto& buffer = readback.readbackBuffer;
  const auto* pixels = static_cast<const SceneDataCapturePixel*>(buffer.allocation_info.pMappedData);
  const auto allocator = svc_.allocationManager.memoryManager()->allocator();
  if (!pixels || !sameCameraExtent(readback.extent, stamp.extent) ||
      vmaInvalidateAllocation(allocator, buffer.allocation, 0, readback.readbackSize) != VK_SUCCESS) {
    callback({}, "The camera placement data could not be read from the retired frame");
    return;
  }
  callback({pixels, size_t(stamp.extent.width) * stamp.extent.height}, {});
}

geometry::gltf::AnimatedCameraState RendererFrontend::calibratedRenderCamera(
    const robotics::SensorCameraSettings& settings, const glm::dmat4& worldFromCamera,
    double metresPerRendererUnit) {
  geometry::gltf::AnimatedCameraState camera;
  camera.view = glm::mat4(glm::inverse(worldFromCamera));
  camera.projection = glm::mat4(robotics::sensorCameraProjection(settings, metresPerRendererUnit));
  camera.shadowProjection = camera.projection;
  camera.nearPlane = static_cast<float>(settings.nearMeters / metresPerRendererUnit);
  camera.farPlane = static_cast<float>(settings.farMeters / metresPerRendererUnit);
  if (!std::isfinite(camera.farPlane) || camera.nearPlane <= 0.0f || camera.farPlane <= camera.nearPlane)
    throw std::runtime_error("Calibrated camera clipping range exceeds renderer precision");
  camera.data.viewProj = camera.projection * camera.view;
  camera.data.inverseViewProj = glm::mat4(glm::inverse(glm::dmat4(camera.data.viewProj)));
  camera.data.unjitteredViewProj = camera.data.viewProj;
  camera.data.cameraWorldPosition = glm::vec4(worldFromCamera[3]);
  camera.data.cameraForward = glm::vec4(-glm::dvec3(worldFromCamera[2]), 0.0);
  for (const auto* matrix : {&camera.projection, &camera.view, &camera.data.inverseViewProj})
    for (int column = 0; column < 4; ++column)
      for (int row = 0; row < 4; ++row)
        if (!std::isfinite((*matrix)[column][row]))
          throw std::runtime_error("Calibrated camera pose or projection exceeds renderer precision");
  return camera;
}

const container::geometry::gltf::AnimatedCameraState*
RendererFrontend::renderCameraOverride() const noexcept {
  if (sensorCameraCapture_.camera)
    return &*sensorCameraCapture_.camera;
  if (cameraPlacementPreview_.camera)
    return &*cameraPlacementPreview_.camera;
  if (photoRegistrationCamera_)
    return &*photoRegistrationCamera_;
  if (neuralCaptureCamera_)
    return &*neuralCaptureCamera_;
  return gltfAnimationCamera_ ? &*gltfAnimationCamera_ : nullptr;
}

void RendererFrontend::submitSensorCameraFrame(uint32_t frameSlot) {
  auto& capture = sensorCameraCapture_;
  auto& slot = capture.inFlight.at(frameSlot);
  if (slot || !capture.requested || !sceneDataCapture_.slots.at(frameSlot).recorded)
    throw std::logic_error("Sensor camera readback slot was not ready for submission");
  slot = capture.requested;
  capture.requested.reset();
  screenshot_.pending = false;
  if (capture.benchmark)
    sampleSensorCameraBenchmarkMemory(*capture.benchmark);
}

void RendererFrontend::recordSensorStereoEye(
    const SensorCameraObservation& observation, std::span<const SceneDataCapturePixel> surfaces) {
  auto& capture = sensorCameraCapture_;
  const auto& playback = *svc_.config.sensorCameraPlayback;
  const auto& rig = *playback.stereo;
  const auto sampleIndex = observation.frame.sampleIndex;
  auto& pair = capture.pendingStereo[sampleIndex];
  if (capture.pendingStereo.size() > capture.inFlight.size() + 1)
    throw std::logic_error("Stereo camera capture has too many incomplete pairs");

  auto& eye = pair.eyes[observation.eye == SensorCameraEye::Right ? 1 : 0];
  if (eye)
    throw std::logic_error("Stereo camera captured an eye twice for the same sample");
  eye.emplace();
  eye->frame = observation.frame;
  // The mapped readback belongs to a reusable GPU slot. A pair may arrive in
  // either order, so retain an owned depth and surface-ID snapshot per eye.
  eye->surfaces.resize(surfaces.size());
  std::ranges::transform(surfaces, eye->surfaces.begin(), [](const SceneDataCapturePixel& surface) {
    return robotics::StereoSurfacePixel{surface.depth, surface.objectId};
  });
  if (!pair.eyes[0] || !pair.eyes[1]) return;

  const auto& left = *pair.eyes[0];
  const auto& right = *pair.eyes[1];
  if (left.frame.tick != right.frame.tick || left.frame.seconds != right.frame.seconds)
    throw std::logic_error("Stereo camera eyes must share a committed tick");
  const auto correspondence = robotics::computeStereoCorrespondence(
      playback.settings, rig.right, rig.baselineMeters, left.surfaces, right.surfaces);
  const auto encoded = encodeStereoCorrespondenceFrame(
      correspondence, playback.settings.width, playback.settings.height, left.frame, right.frame);
  const auto stem = std::format("pair-{:08}", sampleIndex);
  const auto publish = container::util::AtomicFilePublication::CreateNew;
  container::util::writeFileAtomically(capture.directory / (stem + ".exr"), encoded.exrBytes(), publish);
  container::util::writeFileAtomically(capture.directory / (stem + ".json"), encoded.metadataJson, publish);
  capture.pendingStereo.erase(sampleIndex);
  ++capture.completedPairs;
}

void RendererFrontend::recordSensorOpticalFlow(
    const SensorCameraObservation& observation, std::span<const SceneDataCapturePixel> surfaces) {
  auto& capture = sensorCameraCapture_;
  auto& flow = *capture.opticalFlow;
  const auto& playback = *svc_.config.sensorCameraPlayback;
  const bool rightEye = observation.eye == SensorCameraEye::Right;
  auto& sequence = flow.eyes[rightEye ? 1 : 0];
  const auto& frame = observation.frame;
  if (frame.sampleIndex >= playback.frames.size() || frame.sampleIndex < sequence.nextSample ||
      sequence.pending.contains(frame.sampleIndex))
    throw std::logic_error("Optical flow received an unexpected or duplicate camera sample");
  const auto& scheduled = playback.frames[frame.sampleIndex];
  if (frame.tick != scheduled.tick || frame.seconds != scheduled.seconds ||
      frame.sampleIndex - sequence.nextSample >= capture.inFlight.size())
    throw std::logic_error("Optical flow camera sample does not match the outstanding capture schedule");

  // The mapped readback will be overwritten when this frame slot is reused.
  auto snapshot = svc_.config.sensorGltfLabels
      ? captureOpticalFlowSurfaces(surfaces, capture.gltfLabels)
      : captureOpticalFlowSurfaces(surfaces, capture.labels);
  sequence.pending.emplace(frame.sampleIndex, SensorCameraOpticalFlowCapture::Frame{frame, std::move(snapshot)});

  const auto movingPoses = [&](uint64_t tick) {
    std::vector<robotics::OpticalFlowRigidPose> poses;
    if (const auto& moving = playback.movingBim) {
      const auto& deltas = moving->tickDeltas.at(tick);
      if (deltas.size() != flow.movingBimInstanceIds.size())
        throw std::logic_error("Optical flow does not have complete committed BIM poses for this tick");
      poses.reserve(deltas.size());
      for (size_t entity = 0; entity < deltas.size(); ++entity)
        poses.push_back({flow.movingBimInstanceIds[entity], deltas[entity]});
    }
    return poses;
  };
  const auto& settings = rightEye ? playback.stereo->right : playback.settings;
  while (true) {
    const auto ready = sequence.pending.find(sequence.nextSample);
    if (ready == sequence.pending.end()) break;
    auto& current = ready->second;
    if (const auto& previous = sequence.previous) {
      const auto fromPoses = movingPoses(previous->camera.tick);
      const auto toPoses = movingPoses(current.camera.tick);
      const auto correspondence = robotics::computeOpticalFlow(settings,
          {previous->camera, previous->surfaces, fromPoses}, {current.camera, current.surfaces, toPoses});
      const auto encoded = encodeOpticalFlowFrame(correspondence, settings, previous->camera, current.camera);
      const auto directory = capture.directory / opticalFlowDirectory(playback.stereo.has_value(), rightEye);
      const auto stem = std::format("flow-{:08}", previous->camera.sampleIndex);
      const auto publish = container::util::AtomicFilePublication::CreateNew;
      container::util::writeFileAtomically(directory / (stem + ".exr"), encoded.exrBytes(), publish);
      container::util::writeFileAtomically(directory / (stem + ".json"), encoded.metadataJson, publish);
    }
    sequence.previous = std::move(current);
    sequence.pending.erase(ready);
    ++sequence.nextSample;
  }
}

void RendererFrontend::retireSensorCameraFrame(uint32_t frameSlot) {
  auto& capture = sensorCameraCapture_;
  if (frameSlot >= capture.inFlight.size() || !capture.inFlight[frameSlot])
    return;
  const auto& color = screenshot_.readbacks.at(frameSlot);
  const auto& surfaces = sceneDataCapture_.slots.at(frameSlot).readback;
  const auto allocator = svc_.allocationManager.memoryManager()->allocator();
  const auto mappedReadback = [allocator](const HostReadbackSlot& slot) -> const void* {
    const auto& buffer = slot.readbackBuffer;
    const void* pixels = buffer.allocation_info.pMappedData;
    if (!pixels || vmaInvalidateAllocation(allocator, buffer.allocation, 0, slot.readbackSize) != VK_SUCCESS)
      throw std::runtime_error("Failed to read the retired sensor camera frame");
    return pixels;
  };
  const auto& playback = *svc_.config.sensorCameraPlayback;
  const auto& observation = *capture.inFlight[frameSlot];
  const auto& frame = observation.frame;
  const bool rightEye = observation.eye == SensorCameraEye::Right;
  const auto& settings = rightEye ? playback.stereo->right : playback.settings;
  const size_t pixels = size_t(settings.width) * settings.height;
  const auto movingDeltas = playback.movingBim
      ? std::span<const glm::dmat4>(playback.movingBim->tickDeltas.at(frame.tick))
      : std::span<const glm::dmat4>{};
  const auto timeNow = [&] {
    return capture.benchmark ? BenchmarkClock::now() : BenchmarkClock::time_point{};
  };
  const auto rgbStart = timeNow();
  const auto* rgb = static_cast<const float*>(mappedReadback(color));
  const auto depthStart = timeNow();
  const auto* depthLabels = static_cast<const SceneDataCapturePixel*>(mappedReadback(surfaces));
  const auto encodeStart = timeNow();
  const auto encoded = svc_.config.sensorGltfLabels
      ? encodeGltfSensorCameraFrame({rgb, pixels * 4}, {depthLabels, pixels}, capture.gltfLabels,
                                   settings, frame, svc_.config.sensorIncludeNormals)
      : encodeSensorCameraFrame({rgb, pixels * 4}, {depthLabels, pixels}, capture.labels, settings, frame, movingDeltas);
  const auto writeStart = timeNow();
  const auto stem = std::format("frame-{:08}", frame.sampleIndex);
  const auto publish = container::util::AtomicFilePublication::CreateNew;
  const auto directory = playback.stereo ? capture.directory / (rightEye ? "right" : "left") : capture.directory;
  container::util::writeFileAtomically(directory / (stem + ".exr"), encoded.exrBytes(), publish);
  container::util::writeFileAtomically(directory / (stem + ".json"), encoded.metadataJson, publish);
  if (playback.stereo)
    recordSensorStereoEye(observation, {depthLabels, pixels});
  if (capture.opticalFlow)
    recordSensorOpticalFlow(observation, {depthLabels, pixels});
  if (capture.bopGeometry)
    writeBopFrameMasks(*capture.bopGeometry, settings, frame, capture.directory);
  if (auto& benchmark = capture.benchmark) {
    using Timestamps = FrameSensorTimestamps;
    SensorCameraBenchmarkSample sample{
        .tick = frame.tick,
        .sampleIndex = frame.sampleIndex,
        .rgbReadbackBytes = color.readbackSize,
        .depthLabelsReadbackBytes = surfaces.readbackSize,
        .outputBytes = encoded.exrSize + encoded.metadataJson.size(),
        .cpuRgbInvalidateMs = milliseconds(depthStart - rgbStart),
        .cpuDepthLabelsInvalidateMs = milliseconds(encodeStart - depthStart),
        .cpuEncodeMs = milliseconds(writeStart - encodeStart),
        .cpuWriteMs = milliseconds(BenchmarkClock::now() - writeStart)};
    if (benchmark->queryPool) {
      // Both paths into retirement already waited the graphics fence. Read
      // this slot's completed writes before its query range can be reused.
      std::array<uint64_t, Timestamps::Count> timestamps{};
      if (vkGetQueryPoolResults(svc_.ctx.deviceWrapper->device(), benchmark->queryPool,
                               frameSlot * Timestamps::Count, Timestamps::Count,
                               sizeof(timestamps), timestamps.data(), sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        const auto bits = benchmark->timestampValidBits;
        const auto mask = bits >= 64 ? std::numeric_limits<uint64_t>::max() : (uint64_t{1} << bits) - 1;
        const auto start = timestamps[Timestamps::CaptureBegin];
        for (auto& timestamp : timestamps)
          timestamp = (timestamp - start) & mask;
        if (std::ranges::is_sorted(timestamps)) {
          const auto milliseconds = [&](uint64_t ticks) {
            return double(ticks) * benchmark->timestampPeriodNs * 1e-6;
          };
          // Depth readback interrupts the deferred scene draw. Sum the
          // intervals on either side up to the scene-linear RGB pass.
          sample.gpuSceneRenderMs = milliseconds(timestamps[Timestamps::DepthBegin] +
              (timestamps[Timestamps::RgbBegin] - timestamps[Timestamps::DepthEnd]));
          sample.gpuCaptureMs = milliseconds(timestamps[Timestamps::RgbEnd]);
          sample.gpuRgbReadbackMs = milliseconds(timestamps[Timestamps::RgbEnd] - timestamps[Timestamps::RgbBegin]);
          sample.gpuDepthLabelsReadbackMs =
              milliseconds(timestamps[Timestamps::DepthEnd] - timestamps[Timestamps::DepthBegin]);
        }
      }
    }
    benchmark->samples.push_back(sample);
  }
  capture.inFlight[frameSlot].reset();
  ++capture.completed;
}

void RendererFrontend::finishSensorCameraCapture() {
  auto& capture = sensorCameraCapture_;
  const auto waitStart = capture.benchmark ? BenchmarkClock::now() : BenchmarkClock::time_point{};
  subs_.frameSyncManager->waitForAllFrames();
  const auto finalFenceWaitMs = capture.benchmark ? milliseconds(BenchmarkClock::now() - waitStart) : 0.0;
  for (uint32_t slot = 0; slot < capture.inFlight.size(); ++slot)
    retireSensorCameraFrame(slot);
  const auto& playback = *svc_.config.sensorCameraPlayback;
  const auto frameCount = playback.frames.size();
  const auto expectedObservations = playback.stereo ? 2 * frameCount : frameCount;
  if (capture.requested || capture.completed != expectedObservations ||
      (playback.stereo && (capture.completedPairs != frameCount || !capture.pendingStereo.empty())))
    throw std::runtime_error("Sensor camera dataset stopped before capturing every scheduled frame");
  if (capture.opticalFlow) {
    const auto expectedEyes = playback.stereo ? 2u : 1u;
    const auto eyes = std::span(capture.opticalFlow->eyes).first(expectedEyes);
    if (!std::ranges::all_of(eyes, [frameCount](const auto& sequence) {
          return sequence.nextSample == frameCount && sequence.pending.empty();
        }))
      throw std::runtime_error("Optical flow dataset stopped before pairing every scheduled frame");
  }
  restoreSensorCameraModel();
  const auto& simulationReportSha256 = svc_.config.sensorCameraPlayback->simulationReportSha256;
  const auto& gltfLabels = svc_.config.sensorGltfLabels;
  nlohmann::json manifest{
      {"schema", "container.sensor-camera-dataset"}, {"version", gltfLabels ? 2 : 1},
      {"frameCount", capture.completed}, {"labels", "labels.json"},
      {"sceneSource", gltfLabels ? robotics::gltfSensorLabelSourceJson(*gltfLabels)
                                 : robotics::bimSceneSourceJson(capture.sceneSource)},
      {"simulationReportSha256", simulationReportSha256
          ? nlohmann::json(*simulationReportSha256) : nlohmann::json(nullptr)},
      {"frameImagePattern", "frame-%08d.exr"}, {"frameMetadataPattern", "frame-%08d.json"},
      {"colorSpace", "linear-sRGB"}, {"depthUnits", "metres"},
      {"surfacePolicy", "opaque-and-alpha-mask"}};
  if (gltfLabels) {
    manifest["sourceKind"] = "gltf";
    manifest["build"] = rendererBuildMetadata();
    const auto variant = subs_.sceneManager->selectedMaterialVariant();
    manifest["materialVariantIndex"] = variant ? nlohmann::json(*variant) : nlohmann::json(nullptr);
    manifest["pixelOrigin"] = "top-left";
    manifest["depthConvention"] = "positive optical-axis distance in metres";
    manifest["transparencyPolicy"] = "Active alpha-blended and transmissive surfaces are rejected";
    manifest["unlabelledSurfacePolicy"] = "Retain RGB, depth and optional normals with zero instance and class IDs";
    manifest["idChannels"] = {{"instance", "InstanceID"}, {"class", "ClassID"}, {"type", "UINT"},
                              {"background", 0}};
    if (svc_.config.sensorIncludeNormals)
      manifest["normals"] = {{"channels", {"N.X", "N.Y", "N.Z"}}, {"type", "FLOAT"},
                              {"space", "REP-103 world"}, {"kind", "G-buffer shading normal"}};
  }
  if (svc_.swapChainManager.offscreen())
    manifest["captureTarget"] = "offscreen";
  if (const auto& moving = svc_.config.sensorCameraPlayback->movingBim)
    manifest["bimMovingEntityIds"] = moving->entityIds;
  if (const auto& appearance = svc_.config.sensorCameraPlayback->settings.appearance) {
    manifest["appearance"] = {{"algorithm", "splitmix64-v1"}, {"seed", appearance->seed},
        {"lightingVariation", appearance->lightingVariation}, {"materialVariation", appearance->materialVariation},
        {"directionalGain", capture.lighting.directional}, {"environmentGain", capture.lighting.environment}};
  }
  if (const auto& rig = playback.stereo) {
    const auto eyeManifest = [](const robotics::SensorCameraSettings& settings, std::string_view eye) {
      return nlohmann::json{
          {"intrinsics", {{"width", settings.width}, {"height", settings.height}, {"fx", settings.fx},
                          {"fy", settings.fy}, {"cx", settings.cx}, {"cy", settings.cy},
                          {"nearMeters", settings.nearMeters}, {"farMeters", settings.farMeters}}},
          {"frameImagePattern", std::format("{}/frame-%08d.exr", eye)},
          {"frameMetadataPattern", std::format("{}/frame-%08d.json", eye)}};
    };
    using Status = robotics::StereoMatchStatus;
    manifest["schema"] = "container.stereo-camera-dataset";
    manifest["version"] = 1;
    manifest["frameCount"] = capture.completedPairs;
    manifest["sourceKind"] = gltfLabels ? "gltf" : "bim";
    manifest["build"] = rendererBuildMetadata();
    manifest["pixelOrigin"] = "top-left";
    manifest["pixelCenters"] = "i+0.5,j+0.5";
    manifest["worldFrame"] = "REP-103 metres";
    manifest["cameraAxes"] = "+X right, +Y up, -Z forward";
    manifest["matrixLayout"] = "column-major";
    manifest["depthConvention"] = "positive optical-axis distance in metres";
    manifest.erase("frameImagePattern");
    manifest.erase("frameMetadataPattern");
    manifest["left"] = eyeManifest(playback.settings, "left");
    manifest["right"] = eyeManifest(rig->right, "right");
    manifest["baselineMeters"] = rig->baselineMeters;
    manifest["leftFromRight"] = nlohmann::json::array({
        {1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {rig->baselineMeters, 0, 0, 1}});
    manifest["pairImagePattern"] = "pair-%08d.exr";
    manifest["pairMetadataPattern"] = "pair-%08d.json";
    manifest["timing"] = {{"ticksPerSecond", playback.schedule.ticksPerSecond()},
        {"framesPerSecondMilliHz", playback.schedule.samplesPerSecondMilliHz()},
        {"firstTick", playback.frames.front().tick}, {"lastCapturedTick", playback.frames.back().tick}};
    manifest["disparityConvention"] = "source-minus-target-pixels";
    manifest["statusCodes"] = {{"valid", static_cast<uint32_t>(Status::Valid)},
        {"invalidSourceDepth", static_cast<uint32_t>(Status::InvalidSourceDepth)},
        {"outOfImage", static_cast<uint32_t>(Status::OutOfImage)},
        {"occluded", static_cast<uint32_t>(Status::Occluded)},
        {"invalidTargetDepth", static_cast<uint32_t>(Status::InvalidTargetDepth)},
        {"unresolved", static_cast<uint32_t>(Status::Unresolved)}};
  }
  if (capture.opticalFlow) {
    manifest["build"] = rendererBuildMetadata();
    manifest["opticalFlow"] = sensorOpticalFlowManifest(playback, static_cast<bool>(gltfLabels));
  }
  if (capture.bopGeometry)
    manifest["bopGeometry"] = kBopGeometryDocument;
  container::util::writeFileAtomically(capture.directory / "dataset.json", manifest.dump(2) + '\n',
      container::util::AtomicFilePublication::CreateNew);
  capture.opticalFlow.reset();
  capture.bopGeometry.reset();
  if (capture.benchmark)
    writeSensorCameraBenchmark(finalFenceWaitMs);
}

void RendererFrontend::writeSensorCameraBenchmark(double finalFenceWaitMs) {
  using Json = nlohmann::json;
  auto& benchmark = *sensorCameraCapture_.benchmark;
  sampleSensorCameraBenchmarkMemory(benchmark);
  const auto& settings = svc_.config.sensorCameraPlayback->settings;
  VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
  VkPhysicalDeviceProperties2 device{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  device.pNext = &driver;
  vkGetPhysicalDeviceProperties2(svc_.ctx.deviceWrapper->physicalDevice(), &device);

  std::ranges::sort(benchmark.samples, {}, &SensorCameraBenchmarkSample::sampleIndex);
  Json frames = Json::array();
  size_t timedFrames = 0;
  for (const auto& sample : benchmark.samples) {
    if (sample.gpuCaptureMs) ++timedFrames;
    frames.push_back({{"tick", sample.tick}, {"sampleIndex", sample.sampleIndex},
        {"rgbReadbackBytes", sample.rgbReadbackBytes}, {"depthLabelsReadbackBytes", sample.depthLabelsReadbackBytes},
        {"gpuSceneRenderMs", sample.gpuSceneRenderMs ? Json(*sample.gpuSceneRenderMs) : Json(nullptr)},
        {"gpuCaptureMs", sample.gpuCaptureMs ? Json(*sample.gpuCaptureMs) : Json(nullptr)},
        {"gpuRgbReadbackMs", sample.gpuRgbReadbackMs ? Json(*sample.gpuRgbReadbackMs) : Json(nullptr)},
        {"gpuDepthLabelsReadbackMs", sample.gpuDepthLabelsReadbackMs ? Json(*sample.gpuDepthLabelsReadbackMs) : Json(nullptr)},
        {"cpuRgbInvalidateMs", sample.cpuRgbInvalidateMs},
        {"cpuDepthLabelsInvalidateMs", sample.cpuDepthLabelsInvalidateMs},
        {"cpuEncodeMs", sample.cpuEncodeMs}, {"cpuWriteMs", sample.cpuWriteMs},
        {"outputBytes", sample.outputBytes}});
  }
  const auto& gpu = device.properties;
  const auto status = benchmark.queryPool && timedFrames < benchmark.samples.size()
      ? "one or more frame timing intervals were unavailable or out of order after fence retirement"
      : benchmark.timestampStatus;
  const Json report{
      {"schema", "container.sensor-camera-benchmark"}, {"version", 1},
      {"build", rendererBuildMetadata()},
      {"captureTarget", svc_.swapChainManager.offscreen() ? "offscreen" : "window"},
      {"device", {{"name", gpu.deviceName}, {"vendorId", gpu.vendorID}, {"deviceId", gpu.deviceID},
                  {"driverVersion", gpu.driverVersion}, {"apiVersion", gpu.apiVersion},
                  {"driverId", driver.driverID}, {"driverName", driver.driverName}, {"driverInfo", driver.driverInfo}}},
      {"width", settings.width}, {"height", settings.height},
      {"gpuTiming", {{"source", benchmark.queryPool ? "timestamp-query" : "none"},
                     {"available", timedFrames != 0}, {"status", status}, {"timedFrames", timedFrames},
                     {"timestampValidBits", benchmark.timestampValidBits},
                     {"timestampPeriodNs", benchmark.timestampPeriodNs},
                     {"sceneScope", "graphics command buffer start through the scene-linear pass start, excluding depth and labels readback"},
                     {"captureScope", "graphics command buffer start through the RGB host visibility barrier"},
                     {"rgbScope", "scene-linear post-process draw and RGB host visibility barrier"},
                     {"depthLabelsScope", "depth layout transitions, metric depth and ID compute, host visibility barrier"}}},
      {"memory", {{"allocationBytes", benchmark.latestMemory.allocationBytes},
                  {"deviceLocalBytes", benchmark.latestMemory.deviceLocalBytes},
                  {"sampledPeakAllocationBytes", benchmark.peakMemory.allocationBytes},
                  {"sampledPeakDeviceLocalBytes", benchmark.peakMemory.deviceLocalBytes},
                  {"sampleCount", benchmark.memorySampleCount},
                  {"sampling", "capture start, each captured frame submission, and capture completion"}}},
      {"finalFenceWaitMs", finalFenceWaitMs}, {"frames", std::move(frames)}};
  container::util::writeFileAtomically(svc_.config.sensorBenchmarkPath, report.dump(2) + '\n',
      container::util::AtomicFilePublication::CreateNew);
}

}  // namespace container::renderer
