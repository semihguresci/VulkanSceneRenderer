#include "Container/renderer/core/RenderTechnique.h"
#include "Container/launch/LaunchRequest.h"

#include "Container/renderer/deferred/DeferredRasterTechnique.h"
#include "Container/renderer/forward/ForwardRasterTechnique.h"
#include "Container/renderer/pathtracing/ReferencePathTracingTechnique.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace container::renderer {

namespace {

constexpr auto& kTechniqueNames = launch::techniques;

constexpr std::array kTechniqueDisplayNames{
    std::string_view{"Deferred raster"},
    std::string_view{"Forward rendering"},
    std::string_view{"Vulkan ray tracing"},
    std::string_view{"Path tracing"},
    std::string_view{"Gaussian splatting"},
    std::string_view{"Radiance field"},
};

constexpr std::array<RenderTechniqueDescriptor, kTechniqueNames.size()>
    kTechniqueDescriptors{{
        {.id = RenderTechniqueId::DeferredRaster,
         .name = launch::techniqueName(launch::Technique::DeferredRaster),
         .displayName = "Deferred raster",
         .implemented = true},
        {.id = RenderTechniqueId::ForwardRaster,
         .name = launch::techniqueName(launch::Technique::ForwardRaster),
         .displayName = "Forward rendering",
         .implemented = true},
        {.id = RenderTechniqueId::RayTracing,
         .name = launch::techniqueName(launch::Technique::RayTracing),
         .displayName = "Vulkan ray tracing",
         .implemented = true,
         .requiresRayTracing = true},
        {.id = RenderTechniqueId::PathTracing,
         .name = launch::techniqueName(launch::Technique::PathTracing),
         .displayName = "Path tracing",
         .implemented = true,
         .requiresPathTracing = true},
        {.id = RenderTechniqueId::GaussianSplatting,
         .name = launch::techniqueName(launch::Technique::GaussianSplatting),
         .displayName = "Gaussian splatting"},
        {.id = RenderTechniqueId::RadianceField,
         .name = launch::techniqueName(launch::Technique::RadianceField),
         .displayName = "Radiance field"},
    }};

[[nodiscard]] constexpr size_t techniqueIndex(RenderTechniqueId id) {
  return static_cast<size_t>(id);
}

}  // namespace

std::string_view renderTechniqueName(RenderTechniqueId id) {
  const size_t index = techniqueIndex(id);
  if (index >= kTechniqueNames.size()) {
    return "unknown";
  }
  return kTechniqueNames[index];
}

std::string_view renderTechniqueDisplayName(RenderTechniqueId id) {
  const size_t index = techniqueIndex(id);
  if (index >= kTechniqueDisplayNames.size()) {
    return "Unknown";
  }
  return kTechniqueDisplayNames[index];
}

std::span<const RenderTechniqueDescriptor> knownRenderTechniqueDescriptors() {
  return kTechniqueDescriptors;
}

std::optional<RenderTechniqueId> renderTechniqueIdFromName(
    std::string_view name) {
  const auto technique = launch::findTechnique(name);
  if (!technique) return std::nullopt;
  return kTechniqueDescriptors[static_cast<std::size_t>(*technique)].id;
}

void RenderTechniqueRegistry::registerTechnique(
    std::unique_ptr<RenderTechnique> technique) {
  if (!technique) {
    throw std::invalid_argument(
        "RenderTechniqueRegistry cannot register a null technique");
  }
  if (find(technique->id()) != nullptr) {
    throw std::invalid_argument(
        "RenderTechniqueRegistry duplicate technique registration");
  }
  techniques_.push_back(std::move(technique));
}

RenderTechnique* RenderTechniqueRegistry::find(RenderTechniqueId id) {
  const auto it = std::ranges::find_if(
      techniques_, [id](const std::unique_ptr<RenderTechnique>& technique) {
        return technique != nullptr && technique->id() == id;
      });
  return it == techniques_.end() ? nullptr : it->get();
}

const RenderTechnique* RenderTechniqueRegistry::find(
    RenderTechniqueId id) const {
  const auto it = std::ranges::find_if(
      techniques_, [id](const std::unique_ptr<RenderTechnique>& technique) {
        return technique != nullptr && technique->id() == id;
      });
  return it == techniques_.end() ? nullptr : it->get();
}

RenderTechniqueSelection RenderTechniqueRegistry::select(
    RenderTechniqueId requested,
    const RenderSystemContext& context) {
  RenderTechniqueSelection selection{};
  selection.requested = requested;
  selection.selected = requested;

  RenderTechnique* requestedTechnique = find(requested);
  if (requestedTechnique != nullptr) {
    const RenderTechniqueAvailability availability =
        requestedTechnique->availability(context);
    if (availability.available) {
      selection.technique = requestedTechnique;
      return selection;
    }
    selection.unavailableReason = availability.reason;
  } else {
    selection.unavailableReason = "requested technique is not registered";
  }

  RenderTechnique* fallback = find(RenderTechniqueId::DeferredRaster);
  if (fallback == nullptr) {
    return selection;
  }

  const RenderTechniqueAvailability fallbackAvailability =
      fallback->availability(context);
  if (!fallbackAvailability.available) {
    if (selection.unavailableReason.empty()) {
      selection.unavailableReason = fallbackAvailability.reason;
    }
    return selection;
  }

  selection.technique = fallback;
  selection.selected = RenderTechniqueId::DeferredRaster;
  selection.usedFallback = selection.selected != selection.requested;
  return selection;
}

RenderTechniqueRegistry createDefaultRenderTechniqueRegistry() {
  RenderTechniqueRegistry registry;
  registry.registerTechnique(std::make_unique<DeferredRasterTechnique>());
  registry.registerTechnique(std::make_unique<ForwardRasterTechnique>());
  registry.registerTechnique(std::make_unique<ReferencePathTracingTechnique>(true));
  registry.registerTechnique(std::make_unique<ReferencePathTracingTechnique>());
  return registry;
}

}  // namespace container::renderer
