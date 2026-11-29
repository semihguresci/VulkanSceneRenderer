#pragma once

#include "Container/common/CommonMath.h"
#include "Container/common/CommonVulkan.h"
#include "Container/renderer/resources/FrameResourceRegistry.h"
#include "Container/renderer/resources/FrameResources.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace container::gpu {
class AllocationManager;
class PipelineManager;
class SwapChainManager;
class VulkanDevice;
struct AllocatedBuffer;
}  // namespace container::gpu

namespace container::renderer {

void copyOpaqueRasterIds(VkCommandBuffer command, VkImage pickIds, VkImage snapshot,
                         VkExtent2D extent, VkPipelineStageFlags2 readStage);

// Per-node data in the OIT linked list. The layout is consumed directly by
// shaders/oit_common.slang; keep alignment and field order in sync with
// TransparentNode.
struct OitNode {
  alignas(16) glm::vec4 color{0.0f};
  alignas(4)  float     depth{0.0f};
  alignas(4)  uint32_t  next{~0u};
  alignas(4)  uint32_t  flags{0u};
  alignas(4)  uint32_t  fogSortRank{0u};
};

// Uniform uploaded per-frame for the OIT resolve pass.
struct OitMetadata {
  alignas(4) uint32_t nodeCapacity{0};
  alignas(4) uint32_t viewportWidth{0};
  alignas(4) uint32_t viewportHeight{0};
  alignas(4) uint32_t counterLimit{0};
};

static_assert(sizeof(OitNode) == 32,
              "OitNode must match shaders/oit_common.slang TransparentNode.");
static_assert(offsetof(OitNode, color) == 0, "OitNode.color offset");
static_assert(offsetof(OitNode, depth) == 16, "OitNode.depth offset");
static_assert(offsetof(OitNode, next) == 20, "OitNode.next offset");
static_assert(offsetof(OitNode, flags) == 24, "OitNode.flags offset");
static_assert(offsetof(OitNode, fogSortRank) == 28, "OitNode.fogSortRank offset");
static_assert(sizeof(OitMetadata) == 16,
              "OitMetadata must match shaders/oit_common.slang OitMetadataBuffer.");
static_assert(offsetof(OitMetadata, nodeCapacity) == 0,
              "OitMetadata.nodeCapacity offset");
static_assert(offsetof(OitMetadata, viewportWidth) == 4,
              "OitMetadata.viewportWidth offset");
static_assert(offsetof(OitMetadata, viewportHeight) == 8,
              "OitMetadata.viewportHeight offset");
static_assert(offsetof(OitMetadata, counterLimit) == 12,
              "OitMetadata.counterLimit offset");

// Aggregated format bundle passed into FrameResourceManager::create().
struct GBufferFormats {
  VkFormat depthStencil{VK_FORMAT_UNDEFINED};
  VkFormat sceneColor{VK_FORMAT_R16G16B16A16_SFLOAT};
  VkFormat albedo{VK_FORMAT_R8G8B8A8_UNORM};
  VkFormat normal{VK_FORMAT_R16G16B16A16_SFLOAT};
  VkFormat material{VK_FORMAT_R32G32B32A32_SFLOAT};
  VkFormat emissive{VK_FORMAT_R16G16B16A16_SFLOAT};
  VkFormat specular{VK_FORMAT_R16G16B16A16_SFLOAT};
  VkFormat pickId{VK_FORMAT_R32_UINT};
  VkFormat materialLayers{VK_FORMAT_R16G16B16A16_SFLOAT};
  VkFormat materialSheen{VK_FORMAT_R16G16B16A16_SFLOAT};
  VkFormat oitHeadPointer{VK_FORMAT_R32_UINT};

  // Returns a GBufferFormats initialised with all defaults except
  // depthStencil, which must be queried from RenderPassManager at runtime.
  [[nodiscard]] static GBufferFormats defaults() {
    return {};  // all member initialisers above already hold the defaults
  }
};

class FrameResourceManager {
 public:
  class PreparedAuxiliaryBindings {
   public:
    PreparedAuxiliaryBindings() noexcept;
    ~PreparedAuxiliaryBindings();
    PreparedAuxiliaryBindings(PreparedAuxiliaryBindings&&) noexcept;
    PreparedAuxiliaryBindings& operator=(PreparedAuxiliaryBindings&&) noexcept;
    PreparedAuxiliaryBindings(const PreparedAuxiliaryBindings&) = delete;
    PreparedAuxiliaryBindings& operator=(const PreparedAuxiliaryBindings&) = delete;
    explicit operator bool() const noexcept;
   private:
    friend class FrameResourceManager;
    struct State;
    std::unique_ptr<State> state_;
  };
  FrameResourceManager(
      std::shared_ptr<container::gpu::VulkanDevice> device,
      container::gpu::AllocationManager&            allocationManager,
      container::gpu::PipelineManager&            pipelineManager,
      container::gpu::SwapChainManager&                     swapChainManager,
      VkCommandPool                                  commandPool);

  ~FrameResourceManager();
  FrameResourceManager(const FrameResourceManager&) = delete;
  FrameResourceManager& operator=(const FrameResourceManager&) = delete;

  // Call once after pipeline manager is ready.
  void createDescriptorSetLayouts();
  void createGBufferSampler();

  [[nodiscard]] VkDescriptorSetLayout lightingLayout()    const { return lightingLayout_; }
  [[nodiscard]] VkDescriptorSetLayout postProcessLayout() const { return postProcessLayout_; }
  [[nodiscard]] VkDescriptorSetLayout oitLayout()         const { return oitLayout_; }
  [[nodiscard]] VkSampler             gBufferSampler()    const { return gBufferSampler_; }

  // Create / recreate per-swapchain-image attachments, descriptor sets, and
  // OIT storage. Call after swapchain resize or any layout-affecting resource
  // change.
  void create(const GBufferFormats&                    formats,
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
              VkExtent2D sceneExtent = {});

  void destroy();
  void ensureTemporalAttachments();
  // Call only for the acquired image after its previous submission retires.
  [[nodiscard]] VkImage prepareSceneRefraction(uint32_t imageIndex, bool requested,
                                               bool multisampled);

  // Supply the retired image for ordinary rendering. Omit it only when all
  // descriptor readers have been retired or the sets have just been created.
  void updateDescriptorSets(std::span<const container::gpu::AllocatedBuffer> cameraBuffers,
                            const container::gpu::AllocatedBuffer& objectBuffer,
                            VkImageView shadowAtlasView = VK_NULL_HANDLE,
                            VkSampler   shadowSampler   = VK_NULL_HANDLE,
                            std::span<const container::gpu::AllocatedBuffer> shadowUbos = {},
                            VkImageView localShadowAtlasView = VK_NULL_HANDLE,
                            VkSampler   localShadowSampler = VK_NULL_HANDLE,
                            std::span<const container::gpu::AllocatedBuffer> localShadowUbos = {},
                            VkImageView irradianceView    = VK_NULL_HANDLE,
                            VkImageView prefilteredView   = VK_NULL_HANDLE,
                            VkImageView brdfLutView       = VK_NULL_HANDLE,
                            VkSampler   envSampler        = VK_NULL_HANDLE,
                            VkSampler   brdfLutSampler    = VK_NULL_HANDLE,
                            std::span<const VkImageView> aoTextureViews = {},
                            VkSampler   aoSampler         = VK_NULL_HANDLE,
                            std::span<const VkImageView> bloomTextureViews = {},
                            VkSampler   bloomSampler      = VK_NULL_HANDLE,
                            std::span<const container::gpu::AllocatedBuffer> tileGridBuffers = {},
                            VkDeviceSize tileGridBufferSize = 0,
                            std::span<const container::gpu::AllocatedBuffer> exposureStateBuffers = {},
                            VkDeviceSize exposureStateBufferSize = 0,
                            std::span<const VkImageView> anisotropyViews = {},
                            std::span<const VkImageView> diffuseTransmissionViews = {},
                            std::optional<uint32_t> retiredImage = std::nullopt,
                            std::span<const VkImageView> anisotropyMsaaViews = {},
                            std::span<const VkImageView> diffuseTransmissionMsaaViews = {});

  // Detached CPU preparation for deferred lighting bindings 23/24. Each span
  // is empty (the current normal-view fallback) or covers every frame. Views
  // and their owning pass must remain alive through all descriptor readers.
  // Preparation neither writes live sets nor changes the normal update cache.
  [[nodiscard]] PreparedAuxiliaryBindings prepareAuxiliaryBindings(
      std::span<const VkImageView> anisotropyViews,
      std::span<const VkImageView> diffuseTransmissionViews,
      std::span<const VkImageView> anisotropyMsaaViews = {},
      std::span<const VkImageView> diffuseTransmissionMsaaViews = {}) const;
  [[nodiscard]] bool canPublishAuxiliaryBindings(const PreparedAuxiliaryBindings&) const noexcept;
  // Retire graphics/DDGI readers first. Refuses stale/foreign/consumed tokens
  // before any write; success uses fixed stack writes, invalidates the regular
  // descriptor cache and consumes the token, without allocation or GPU waits.
  bool publishAuxiliaryBindings(PreparedAuxiliaryBindings&) noexcept;

  void validateOitFormatSupport() const;
  void validatePickIdFormatSupport() const;

  // Returns true if the OIT node pool was grown (caller must recreate).
  bool growOitPoolIfNeeded(uint32_t imageIndex);

  [[nodiscard]] uint64_t requestedOitNodeCapacity() const;
  [[nodiscard]] uint32_t maxOitNodeCapacity() const { return maxOitNodeCapacity_; }
  [[nodiscard]] bool oitPoolOverflowed() const { return oitPoolOverflowed_; }
  [[nodiscard]] bool oitStorageRangeLimited() const {
    return oitPoolCapacityClamped_ || oitPoolOverflowed_;
  }
  [[nodiscard]] uint64_t oitPoolGrowCount() const { return oitPoolGrowCount_; }

  [[nodiscard]] uint32_t frameCount() const {
    return static_cast<uint32_t>(frames_.size());
  }
  [[nodiscard]] VkExtent2D sceneExtent() const { return sceneExtent_; }
  [[nodiscard]] const FrameResourceRegistry& resourceRegistry() const {
    return resourceRegistry_;
  }
  [[nodiscard]] const FrameResources* frame(uint32_t imageIndex) const;
  [[nodiscard]] FrameResources*       frame(uint32_t imageIndex);
  // The renderer calls this after retiring the last submission for this image.
  [[nodiscard]] VkDeviceAddress publishLightReceiverLinks(
      uint32_t imageIndex, uint64_t generation, std::span<const uint32_t> words);
  void setLinearCaptureTarget(uint32_t imageIndex, VkBuffer buffer = VK_NULL_HANDLE);
  void setPostProcessColorSource(uint32_t imageIndex,VkImageView,VkImageLayout);

 private:
  VkExtent2D sceneExtent_{};
  AttachmentImage createAttachment(VkFormat fmt, VkImageUsageFlags usage,
                                   VkImageAspectFlags aspect,
                                   VkSampleCountFlagBits samples =
                                       VK_SAMPLE_COUNT_1_BIT,
                                   VkExtent2D extent = {}) const;
  void            destroyAttachment(AttachmentImage& a) const;
  void            initializeFrameImages(VkImage newFallbackShadow,
                                        VkImage newFallbackLocalShadow) const;
  void            writeOitMetadata(FrameResources& frame) const;
  void            publishFrameResourceBindings();
  void            ensureFallbackTileGridBuffer();
  void            ensureFallbackExposureStateBuffer();
  void            ensureFallbackShadowDataBuffer();
  void            ensureFallbackShadowResources();
  void            ensureFallbackLocalShadowDataBuffer();
  void            ensureFallbackLocalShadowResources();

  struct DescriptorUpdateKey {
    VkBuffer cameraBuffer{VK_NULL_HANDLE};
    VkBuffer shadowUboBuffer{VK_NULL_HANDLE};
    VkBuffer localShadowUboBuffer{VK_NULL_HANDLE};
    VkImageView shadowAtlasView{VK_NULL_HANDLE};
    VkSampler   shadowSampler{VK_NULL_HANDLE};
    VkImageView localShadowAtlasView{VK_NULL_HANDLE};
    VkSampler   localShadowSampler{VK_NULL_HANDLE};
    VkImageView irradianceView{VK_NULL_HANDLE};
    VkImageView prefilteredView{VK_NULL_HANDLE};
    VkImageView brdfLutView{VK_NULL_HANDLE};
    VkSampler   envSampler{VK_NULL_HANDLE};
    VkSampler   brdfLutSampler{VK_NULL_HANDLE};
    VkImageView aoTextureView{VK_NULL_HANDLE};
    VkSampler   aoSampler{VK_NULL_HANDLE};
    VkImageView bloomTextureView{VK_NULL_HANDLE};
    VkSampler   bloomSampler{VK_NULL_HANDLE};
    VkBuffer    tileGridBuffer{VK_NULL_HANDLE};
    VkDeviceSize tileGridBufferSize{0};
    VkBuffer exposureStateBuffer{VK_NULL_HANDLE};
    VkDeviceSize exposureStateBufferSize{0};
    VkImageView anisotropyView{VK_NULL_HANDLE};
    VkImageView diffuseTransmissionView{VK_NULL_HANDLE};
    VkImageView anisotropyMsaaView{VK_NULL_HANDLE};
    VkImageView diffuseTransmissionMsaaView{VK_NULL_HANDLE};

    bool operator==(const DescriptorUpdateKey&) const = default;
  };

  std::shared_ptr<container::gpu::VulkanDevice> device_;
  container::gpu::AllocationManager*            allocationMgr_{nullptr};
  container::gpu::PipelineManager*            pipelineMgr_{nullptr};
  container::gpu::SwapChainManager*                     swapChain_{nullptr};
  VkCommandPool                                  commandPool_{VK_NULL_HANDLE};
  AttachmentImage sceneRefractionDepthFallback_{};

  VkDescriptorSetLayout lightingLayout_{VK_NULL_HANDLE};
  VkDescriptorSetLayout postProcessLayout_{VK_NULL_HANDLE};
  VkDescriptorSetLayout oitLayout_{VK_NULL_HANDLE};
  VkSampler             gBufferSampler_{VK_NULL_HANDLE};

  VkDescriptorPool lightingPool_{VK_NULL_HANDLE};
  VkDescriptorPool postProcessPool_{VK_NULL_HANDLE};
  VkDescriptorPool oitPool_{VK_NULL_HANDLE};
  container::gpu::AllocatedBuffer fallbackTileGridBuffer_{};
  container::gpu::AllocatedBuffer fallbackExposureStateBuffer_{};
  container::gpu::AllocatedBuffer fallbackShadowDataBuffer_{};
  AttachmentImage                 fallbackShadowAtlas_{};
  VkSampler                       fallbackShadowSampler_{VK_NULL_HANDLE};
  container::gpu::AllocatedBuffer fallbackLocalShadowDataBuffer_{};
  AttachmentImage                 fallbackLocalShadowAtlas_{};
  VkSampler                       fallbackLocalShadowSampler_{VK_NULL_HANDLE};

  GBufferFormats formats_{};
  RenderingPassHandle   depthPrepassPass_{VK_NULL_HANDLE};
  RenderingPassHandle   bimDepthPrepassPass_{VK_NULL_HANDLE};
  RenderingPassHandle   gBufferPass_{VK_NULL_HANDLE};
  RenderingPassHandle   bimGBufferPass_{VK_NULL_HANDLE};
  RenderingPassHandle   transparentPickPass_{VK_NULL_HANDLE};
  RenderingPassHandle   lightingPass_{VK_NULL_HANDLE};
  RenderingPassHandle   deferredLightingMsaaPass_{VK_NULL_HANDLE};
  RenderingPassHandle   forwardLightingPass_{VK_NULL_HANDLE};
  RenderingPassHandle   forwardTransparentPass_{VK_NULL_HANDLE};
  RenderingPassHandle   transformGizmoPass_{VK_NULL_HANDLE};
  VkSampleCountFlagBits sampleCount_{VK_SAMPLE_COUNT_1_BIT};
  VkImageUsageFlags sceneColorMsaaUsage_{VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
  VkImageUsageFlags pickIdMsaaUsage_{VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};

  std::vector<FrameResources> frames_;
  FrameResourceRegistry resourceRegistry_{};
  std::vector<std::optional<DescriptorUpdateKey>> descriptorUpdateKeys_{};
  // A retained token keeps this identity alive, preventing owner-address ABA.
  std::shared_ptr<const uint8_t> descriptorBindingOwner_{std::make_shared<const uint8_t>(0)};
  uint64_t descriptorBindingEpoch_{1};
  uint64_t oitNodeCapacityFloor_{0};
  uint32_t maxOitNodeCapacity_{0};
  uint64_t oitPoolGrowCount_{0};
  bool oitPoolCapacityClamped_{false};
  bool oitPoolOverflowed_{false};

  static constexpr uint32_t kOitAvgNodesPerPixel = 2u;
};

}  // namespace container::renderer
