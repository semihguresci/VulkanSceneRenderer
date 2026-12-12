#pragma once

#include "Container/app/AppConfig.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"

namespace container::app {

inline renderer::VulkanContextOptions makeVulkanContextOptions(const AppConfig& config) {
  renderer::VulkanContextOptions options{};
  options.enableValidationLayers = config.enableValidationLayers;
  options.enableRayQueries = config.enableRayQueries;
  options.experimentalOpacityMicromaps = config.experimentalOpacityMicromaps;
  options.sceneDisplay = !config.screenshotCapturePath.empty();
  options.validationLayers = config.validationLayers;
  options.deviceExtensions = config.deviceExtensions;
  options.optionalDeviceExtensions = config.optionalDeviceExtensions;
  if (config.gfxrecon.enabled())
    options.additionalLayers.push_back(container::capture::kLayerName);
  return options;
}

}  // namespace container::app
