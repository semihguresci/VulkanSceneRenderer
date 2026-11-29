#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/renderer/effects/ScreenReflectionSettings.h"

#include <array>
#include <filesystem>
#include <memory>

namespace container::gpu {
class AllocationManager;
class PipelineManager;
class VulkanDevice;
}

namespace container::renderer {
class FrameResourceManager;
enum class RenderTechniqueId;
struct FrameRecordParams;

inline constexpr std::array kForwardScreenReflectionInputFormats{
    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32_UINT};

[[nodiscard]] bool capturesRawScreenReflectionDiagnostic(const FrameRecordParams& frame);

// Runs after opaque lighting, before the transparent resolve and temporal HDR
// consumers. Its private image holds the original opaque color for hit lookups.
class ScreenReflectionPass {
 public:
  ScreenReflectionPass(std::shared_ptr<gpu::VulkanDevice> device,
                       gpu::AllocationManager& allocator,
                       gpu::PipelineManager& pipelines);
  ~ScreenReflectionPass();

  void createResources(const std::filesystem::path& shaderRoot,
                       const FrameResourceManager& frames, VkExtent2D extent,
                       VkDescriptorSetLayout lightLayout, VkDescriptorSetLayout sceneLayout,
                       RenderTechniqueId technique, ScreenReflectionMode mode,
                       bool requestRayFallback, bool enableHistory);
  [[nodiscard]] bool ready(const FrameRecordParams& frame) const;
  [[nodiscard]] std::array<VkImageView, kForwardScreenReflectionInputFormats.size()>
  forwardInputViews(uint32_t imageIndex) const;
  void prepareForwardInputs(VkCommandBuffer command, uint32_t imageIndex);
  [[nodiscard]] bool multisampleColorReady(const FrameRecordParams& frame) const;
  [[nodiscard]] VkImage multisampleColorImage(uint32_t imageIndex) const;
  [[nodiscard]] VkImageView multisampleColorView(uint32_t imageIndex) const;
  [[nodiscard]] uint32_t recordedSamples() const;
  [[nodiscard]] bool wantsSurfaceIds(const FrameRecordParams& frame) const;
  [[nodiscard]] bool wantsRayScene(const FrameRecordParams& frame) const;
  [[nodiscard]] bool rayFallbackAvailable() const;
  [[nodiscard]] bool rayFallbackActive() const;
  [[nodiscard]] VkDeviceSize allocationBytes() const;
  [[nodiscard]] VkDeviceSize depthPyramidAllocationBytes() const;
  [[nodiscard]] uint32_t depthPyramidMipLevels() const;
  [[nodiscard]] bool depthPyramidUsed() const;
  [[nodiscard]] VkDeviceSize historyAllocationBytes() const;
  [[nodiscard]] VkDeviceSize surfaceIdAllocationBytes() const;
  [[nodiscard]] bool historyAvailable() const;
  [[nodiscard]] bool historyReprojected() const;
  void recordSurfaceIds(VkCommandBuffer command, const FrameRecordParams& frame);
  void record(VkCommandBuffer command, const FrameRecordParams& frame);
  void onSubmitted(bool recorded) noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace container::renderer
