#include "Container/renderer/effects/NeuralCaptureExclusion.h"

#include "Container/utility/AllocationManager.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace container::renderer {
namespace {

struct alignas(16) GpuExclusionRegion {
  glm::vec4 low{}, high{};
};

static_assert(sizeof(GpuExclusionRegion) == 32);

glm::vec4 FloatBounds(const util::SitePoint& point) {
  static constexpr double limit = std::numeric_limits<float>::max();
  const auto coordinate = [](double value) { return static_cast<float>(std::clamp(value, -limit, limit)); };
  return {coordinate(point[0]), coordinate(point[1]), coordinate(point[2]), 0.0f};
}

} // namespace

NeuralCaptureGpuExclusionRegions::NeuralCaptureGpuExclusionRegions(gpu::AllocationManager& allocator,
    std::span<const util::SiteNeuralCaptureExclusionRegion> regions)
    : allocator_(allocator), regions_(regions.begin(), regions.end()) {}

NeuralCaptureGpuExclusionRegions::~NeuralCaptureGpuExclusionRegions() { allocator_.destroyBuffer(buffer_); }

NeuralCaptureGpuExclusionRegions::Regions NeuralCaptureGpuExclusionRegions::prepare(
    gpu::AllocationManager& allocator, VkDevice device,
    std::span<const util::SiteNeuralCaptureExclusionRegion> regions, const Regions& previous) {
  if (regions.empty()) return {};
  if (previous && std::ranges::equal(previous->regions_, regions)) return previous;
  auto output = std::shared_ptr<NeuralCaptureGpuExclusionRegions>(new NeuralCaptureGpuExclusionRegions(allocator, regions));
  std::vector<GpuExclusionRegion> packed;
  packed.reserve(regions.size());
  for (const auto& region : regions)
    packed.push_back({FloatBounds(region.boundsMinMetres), FloatBounds(region.boundsMaxMetres)});
  output->buffer_ = allocator.uploadBuffer(std::as_bytes(std::span(packed)),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
  const VkBufferDeviceAddressInfo info{
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = output->buffer_.buffer};
  output->address_ = vkGetBufferDeviceAddress(device, &info);
  if (!output->address_) throw std::runtime_error("Device address unavailable for capture exclusion regions.");
  return output;
}

} // namespace container::renderer
