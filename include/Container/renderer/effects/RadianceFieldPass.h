#pragma once

#include "Container/common/CommonVulkan.h"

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
struct RadianceFieldAsset;
}

namespace container::renderer {

class NeuralCaptureGpuExclusionRegions;
class RenderGraphBuilder;
struct FrameRecordParams;
struct RadianceFieldGpuGeneration;

struct RadianceFieldLayerDraw {
  std::shared_ptr<const RadianceFieldGpuGeneration> generation;
  glm::dmat4 worldFromTraining{1.0};
  std::shared_ptr<const NeuralCaptureGpuExclusionRegions> exclusions;
};

struct FrameRadianceFieldState {
  std::vector<RadianceFieldLayerDraw> layers;
  VkBuffer sceneClipBuffer{};

  [[nodiscard]] bool hasDraws() const noexcept { return !layers.empty(); }
};

class RadianceFieldPass {
public:
  using PreparedAsset = std::shared_ptr<const RadianceFieldGpuGeneration>;

  RadianceFieldPass(std::shared_ptr<gpu::VulkanDevice>, gpu::AllocationManager&, gpu::PipelineManager&);
  ~RadianceFieldPass();

  RadianceFieldPass(const RadianceFieldPass&) = delete;
  RadianceFieldPass& operator=(const RadianceFieldPass&) = delete;

  void createPipelines(const std::filesystem::path& shaderRoot, VkDescriptorSetLayout frameLightingLayout,
                       VkDescriptorSetLayout oitLayout);
  void releasePipelines() noexcept;

  [[nodiscard]] PreparedAsset prepareAsset(std::shared_ptr<const scene::RadianceFieldAsset> asset);
  void validatePlacement(const RadianceFieldLayerDraw& layer) const;
  // Capture after the previous submission for this swapchain image has retired.
  [[nodiscard]] FrameRadianceFieldState captureFrame(uint32_t imageIndex,
      std::span<const RadianceFieldLayerDraw> layers, VkBuffer sceneClipBuffer = VK_NULL_HANDLE);

  [[nodiscard]] VkDeviceSize allocationBytes() const noexcept;
  [[nodiscard]] bool ready(const FrameRecordParams& frame) const;
  void record(VkCommandBuffer command, const FrameRecordParams& frame);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

void registerRadianceFieldPass(RenderGraphBuilder& graph);

} // namespace container::renderer
