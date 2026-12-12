#include "Container/app/Application.h"
#include "Container/app/DatasetDiagnostics.h"

#include "Container/renderer/core/RendererBuildMetadata.h"
#include "Container/renderer/core/RendererFrontend.h"
#include "Container/app/VulkanContextOptions.h"
#include "Container/robotics/SensorCamera.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/VulkanLoaderVersionError.h"
#include "Container/utility/WindowManager.h"

#include <cstdlib>
#include <filesystem>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace container::app {

int writeDatasetDiagnostics(const AppConfig& config, const std::filesystem::path& report) {
  using nlohmann::json;
  namespace fs = std::filesystem;
  if (report.empty() || !report.has_filename() || fs::exists(fs::symlink_status(report)))
    throw std::invalid_argument("Dataset diagnostics require a new report file in a writable directory");
  json result{{"schema", "container.renderer-dataset-diagnostics"}, {"version", 1}, {"ok", false},
              {"build", renderer::rendererBuildMetadata()}, {"device", nullptr},
              {"backends", {{"vulkanOffscreen", {{"enabled", false}, {"scope", "device-and-render-target"}}},
                            {"deferredRaster", {{"supported", false}}}}}};
  auto& capabilities = result["backends"];
  std::string stage = "vulkan-device";
  try {
    const auto context = renderer::VulkanContextInitializer(makeVulkanContextOptions(config)).initialize({}, nullptr);
    const auto& device = *context.deviceWrapper;
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    queried.pNext = &driver;
    vkGetPhysicalDeviceProperties2(device.physicalDevice(), &queried);
    const auto& hardware = queried.properties;
    result["device"] = {{"name", hardware.deviceName}, {"vendorId", hardware.vendorID},
        {"deviceId", hardware.deviceID}, {"apiVersion", hardware.apiVersion}, {"driverVersion", hardware.driverVersion},
        {"driverId", driver.driverID}, {"driverName", driver.driverName}, {"driverInfo", driver.driverInfo},
        {"maxColorAttachments", hardware.limits.maxColorAttachments},
        {"maxImageDimension2D", hardware.limits.maxImageDimension2D}};
    capabilities["deferredRaster"]["supported"] = true;
    capabilities["rayQuery"] = {{"enabled", device.rayQueriesEnabled()},
                                 {"supported", device.rayQuerySupport().supported()}};
    capabilities["rayTracingPipeline"] = {{"enabled", device.rayTracingPipelineSupported()}};
    stage = "offscreen-target";
    constexpr VkExtent2D extent{64, 64};
    gpu::SwapChainManager offscreen(device.physicalDevice(), device.device(), extent, config.maxFramesInFlight);
    offscreen.initialize();
    capabilities["vulkanOffscreen"].update({{"enabled", true}, {"probeWidth", extent.width}, {"probeHeight", extent.height},
        {"colorFormat", vk::to_string(static_cast<vk::Format>(offscreen.imageFormat()))},
        {"transferSource", offscreen.supportsTransferSrc()}});
    result["ok"] = true;
  } catch (const gpu::VulkanLoaderVersionError& error) {
    const auto detected = error.detectedApiVersion();
    result["error"] = {{"stage", "vulkan-loader"}, {"message", error.what()},
        {"requiredApiVersion", error.requiredApiVersion()},
        {"detectedApiVersion", detected ? json(*detected) : json(nullptr)},
        {"action", "Restore the Vulkan loader from the matching capture package or update the system Vulkan runtime to 1.4 or newer."}};
  } catch (const std::exception& error) {
    result["error"] = {{"stage", stage}, {"message", error.what()},
        {"action", stage == "vulkan-device" ? "Install or update a compatible Vulkan 1.4 GPU driver and check the active ICD."
                                            : "Check GPU memory availability and update the Vulkan driver."}};
  }
  util::writeFileAtomically(report, result.dump(2, ' ', false, json::error_handler_t::replace) + '\n',
                            util::AtomicFilePublication::CreateNew);
  return result.at("ok").get<bool>() ? EXIT_SUCCESS : EXIT_FAILURE;
}

void Application::sensorCameraCaptureLoop() {
  auto directory = std::filesystem::absolute(config_.sensorDatasetPath).lexically_normal();
  if (!directory.has_filename())
    directory = directory.parent_path();
  if (!config_.sensorBenchmarkPath.empty()) {
    auto& benchmark = config_.sensorBenchmarkPath;
    benchmark = std::filesystem::absolute(benchmark).lexically_normal();
    if (!benchmark.has_filename() || benchmark == directory ||
        std::filesystem::exists(std::filesystem::symlink_status(benchmark)))
      throw std::invalid_argument("--sensor-benchmark requires a new file: " +
                                  container::util::pathToUtf8(benchmark));
  }
  std::filesystem::create_directories(directory.parent_path());
  if (!std::filesystem::create_directory(directory))
    throw std::runtime_error("Sensor camera output directory already exists: " +
                             container::util::pathToUtf8(directory));
  if (!config_.sensorBenchmarkPath.empty())
    std::filesystem::create_directories(config_.sensorBenchmarkPath.parent_path());

  // Each frame is published atomically. The dataset manifest is the final
  // commit marker, so interrupted capture cannot look like a complete dataset.
  renderer_->settlePendingModelLoads();
  try {
    renderer_->beginSensorCameraCapture(directory);
    using Eye = container::renderer::RendererFrontend::SensorCameraEye;
    const auto submit = [&](const container::robotics::SensorCameraFrame& frame, Eye eye) {
      renderer_->requestSensorCameraFrame(frame, eye);
      bool submitted = false;
      for (uint32_t retry = 0; retry < 4 && !submitted; ++retry)
        submitted = renderer_->drawFrame(framebufferResized_);
      if (!submitted)
        throw std::runtime_error("Sensor camera could not submit after swapchain recovery");
    };
    const auto& playback = *config_.sensorCameraPlayback;
    for (const auto& frame : playback.frames) {
      if (window_) {
        window_->pollEvents();
        if (window_->shouldClose())
          throw std::runtime_error("Window closed before sensor camera playback was complete");
      }
      submit(frame, Eye::Left);
      if (playback.stereo)
        submit(container::robotics::sensorStereoRightFrame(frame, playback.stereo->baselineMeters), Eye::Right);
    }
    renderer_->finishSensorCameraCapture();
  } catch (...) {
    // Preserve the capture failure if the renderer is already shutting down.
    try { renderer_->restoreSensorCameraModel(); } catch (...) {}
    throw;
  }
  onMainLoop();
}

}  // namespace container::app
