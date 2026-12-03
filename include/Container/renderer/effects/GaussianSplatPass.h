#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/renderer/effects/GaussianSplatFootprintFilter.h"

#include <cstdint>
#include <filesystem>
#include <glm/mat4x4.hpp>
#include <memory>
#include <span>
#include <vector>

namespace container::gpu {
class AllocationManager;
class PipelineManager;
class VulkanDevice;
}

namespace container::scene {
struct GaussianSplatAsset;
}

namespace container::renderer {

class RenderGraphBuilder;
struct FrameRecordParams;
struct GaussianSplatGpuGeneration;
class NeuralCaptureGpuExclusionRegions;

struct GaussianSplatInstance {
  uint32_t fieldIndex{};
  glm::mat4 world{1.0f};
  uint32_t nodeIndex{};
};

struct GaussianSplatDrawBatch {
  std::shared_ptr<const GaussianSplatGpuGeneration> generation;
  std::vector<GaussianSplatInstance> instances;
  std::shared_ptr<const NeuralCaptureGpuExclusionRegions> exclusions;
  bool siteCapture{};
};

struct GaussianSplatLayerDraw {
  std::shared_ptr<const GaussianSplatGpuGeneration> generation;
  glm::mat4 world{1.0f};
  std::shared_ptr<const std::vector<GaussianSplatInstance>> localInstances;
  std::shared_ptr<const NeuralCaptureGpuExclusionRegions> exclusions;
};

struct FrameGaussianSplatState {
  std::vector<GaussianSplatDrawBatch> batches;
  GaussianSplatFootprintFilter footprintFilter{GaussianSplatFootprintFilter::Off};
  VkBuffer sceneClipBuffer{};

  [[nodiscard]] bool hasDraws() const noexcept { return !batches.empty(); }
};

class GaussianSplatPass {
public:
  using PreparedAsset = std::shared_ptr<const GaussianSplatGpuGeneration>;

  GaussianSplatPass(std::shared_ptr<gpu::VulkanDevice>, gpu::AllocationManager&, gpu::PipelineManager&);
  ~GaussianSplatPass();

  GaussianSplatPass(const GaussianSplatPass&) = delete;
  GaussianSplatPass& operator=(const GaussianSplatPass&) = delete;

  // Rebuild after the existing graphics scopes retire. Uploaded assets survive.
  void createPipelines(const std::filesystem::path& shaderRoot,
                       VkDescriptorSetLayout frameLightingLayout, VkDescriptorSetLayout oitLayout,
                       VkDescriptorSetLayout lightLayout,
                       RenderingPassHandle scalarLightingPass, RenderingPassHandle forwardMsaaLightingPass,
                       RenderingPassHandle deferredMsaaLightingPass);
  void releasePipelines() noexcept;

  [[nodiscard]] PreparedAsset prepareAsset(std::shared_ptr<const scene::GaussianSplatAsset> asset,
      bool retainSource = true, VkDeviceSize maxAllocationBytes = VK_WHOLE_SIZE);
  [[nodiscard]] static VkDeviceSize assetAllocationBytes(const PreparedAsset& asset) noexcept;
  void publishAsset(PreparedAsset asset) noexcept;
  void setAsset(std::shared_ptr<const scene::GaussianSplatAsset> asset);

  // Capture only after the previous submission for this swapchain image has retired.
  [[nodiscard]] FrameGaussianSplatState captureFrame(
      uint32_t imageIndex, std::span<const GaussianSplatInstance> instances,
      std::span<const GaussianSplatLayerDraw> siteLayers = {}, VkBuffer sceneClipBuffer = VK_NULL_HANDLE);
  [[nodiscard]] VkDeviceSize allocationBytes() const noexcept;
  [[nodiscard]] bool supportsMultisampleGather() const noexcept;
  [[nodiscard]] bool ready(const FrameRecordParams& frame) const;
  void record(VkCommandBuffer command, const FrameRecordParams& frame) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

void registerGaussianSplatPass(RenderGraphBuilder& graph);

} // namespace container::renderer
