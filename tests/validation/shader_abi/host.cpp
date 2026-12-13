#include "HostTypes.h"
#include <Container/renderer/pipeline/RasterShaderInterface.h>
#include <Container/utility/MaterialSamplerKey.h>

#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using namespace container::renderer::raster;
using Json = nlohmann::json;

const char* name(Set set) {
  switch (set) {
    case Set::Scene: return "Scene";
    case Set::Light: return "Light";
    case Set::Lighting: return "Lighting";
    case Set::Oit: return "Oit";
    case Set::Empty: return "Empty";
    case Set::DdgiRead: return "DdgiRead";
  }
  throw std::logic_error("Unknown raster set");
}

const char* descriptorType(VkDescriptorType type) {
  switch (type) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "uniformBuffer";
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return "storageBuffer";
    case VK_DESCRIPTOR_TYPE_SAMPLER: return "sampler";
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "sampledImage";
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "storageImage";
    default: throw std::logic_error("Unsupported raster descriptor");
  }
}

Json stages(VkShaderStageFlags flags) {
  auto result = Json::array();
  if (flags & VK_SHADER_STAGE_VERTEX_BIT) result.push_back("vertex");
  if (flags & VK_SHADER_STAGE_FRAGMENT_BIT) result.push_back("fragment");
  return result;
}

Json layout(std::span<const VkDescriptorSetLayoutBinding> declarations) {
  auto result = Json::array();
  for (const auto& row : declarations) {
    result.push_back({{"binding", row.binding}, {"type", descriptorType(row.descriptorType)},
                      {"count", row.descriptorCount}, {"stages", stages(row.stageFlags)}});
  }
  return result;
}

Json pipeline(Pipeline pipeline) {
  const auto range = pushRange(pipeline);
  Json result;
  result["push"] = {{"type", "pushConstant"}, {"offset", range.offset}, {"size", range.size},
                    {"stages", stages(range.stageFlags)}};
  for (bool ddgi : {false, true}) {
    auto& order = result[ddgi ? "ddgi" : "base"];
    for (const auto set : sets(pipeline, ddgi)) order.push_back(name(set));
  }
  return result;
}
} // namespace

int main() {
  // The unbounded sampler array has a device-specific capacity. Verify its
  // production maximum here without querying a physical device.
  const Json layouts = {
      {"Scene", layout(sceneBindings(container::material::kMaterialSamplerKeyCount))},
      {"Light", layout(lightBindings())}, {"Lighting", layout(lightingBindings())},
      {"DdgiRead", layout(ddgiReadBindings())}};
  const Json pipelines = {{"GBuffer", pipeline(Pipeline::GBuffer)},
                          {"ForwardOpaque", pipeline(Pipeline::ForwardOpaque)},
                          {"DeferredLighting", pipeline(Pipeline::DeferredLighting)}};
  const Json result = {{"buildId", SHADER_ABI_BUILD_ID}, {"configuration", SHADER_ABI_CONFIG},
                       {"types", shader_abi::hostTypes()}, {"layouts", layouts}, {"pipelines", pipelines}};
  std::cout << result.dump() << '\n';
  return std::cout ? 0 : 1;
}
