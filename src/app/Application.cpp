#include "Container/app/Application.h"

#include "Container/renderer/temporal/TemporalCapture.h"
#include <fstream>
#include <iomanip>
#include <sstream>

#include "Container/common/CommonGLFW.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/CaptureOutputBundle.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/InputManager.h"
#include "Container/utility/Logger.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/VkResultToString.h"
#include "Container/utility/VulkanPipelineCacheCompatibility.h"
#include "Container/utility/WindowManager.h"

#include "Container/renderer/core/RendererFrontend.h"
#include "Container/renderer/core/SceneDataCapture.h"
#include "Container/renderer/platform/VulkanContext.h"
#include "Container/app/VulkanContextOptions.h"
#include "Container/renderer/platform/WindowInputBridge.h"
#include "Container/renderer/resources/CommandBufferManager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#include <dwmapi.h>
#endif

namespace container::app {
namespace {

namespace fs = std::filesystem;

VkFormat captureSwapchainFormat(container::temporal::CaptureSwapchainFormat format) {
  using container::temporal::CaptureSwapchainFormat;
  switch (format) {
  case CaptureSwapchainFormat::Bgra8Srgb: return VK_FORMAT_B8G8R8A8_SRGB;
  case CaptureSwapchainFormat::Rgba8Srgb: return VK_FORMAT_R8G8B8A8_SRGB;
  case CaptureSwapchainFormat::Bgra8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
  case CaptureSwapchainFormat::Rgba8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
  }
  throw std::logic_error("Unknown capture swapchain format");
}

fs::path captureTelemetryPath(fs::path image) {
  return image.replace_extension(".telemetry.json");
}

fs::path captureMetadataPath(fs::path image) {
  image += ".capture.json";
  return image;
}

}  // namespace

Application::Application(AppConfig config)
    : config_(std::move(config)) {
  if (config_.gfxrecon.enabled())
    config_.gfxrecon = container::capture::loadSession(config_.gfxrecon.sessionPath);
}

Application::~Application() {
  if (vulkanContext_) {
    try { cleanup(); } catch (...) {}
  }
}

void Application::run() {
  if (config_.offscreenCapture) {
    const bool captureRequested = config_.sensorCameraPlayback ||
        !config_.sensorGltfLabelTemplate.empty() || !config_.screenshotCapturePath.empty();
    if (!captureRequested || config_.enableGui || config_.gfxrecon.enabled())
      throw std::invalid_argument("Offscreen Vulkan capture requires an export job with no editor UI or live GPU recording");
    inputManager_ = std::make_unique<container::window::InputManager>();
  } else {
    initWindow();
  }
  initVulkan();
  mainLoop();
  if (renderer_) renderer_->finishReviewRecovery(true);
  cleanup();
}

// ---------------------------------------------------------------------------
// Lifecycle stages
// ---------------------------------------------------------------------------

void Application::initWindow() {
  windowManager_ = std::make_unique<container::window::WindowManager>();
  container::window::WindowManager::WindowConfig windowConfig{};
  windowConfig.width = config_.windowWidth;
  windowConfig.height = config_.windowHeight;
  windowConfig.title = "VulkanSceneRenderer";
  windowConfig.visible = config_.windowVisible;
  windowConfig.decorated = config_.windowDecorated;
  windowConfig.focused = config_.windowVisible;
  windowConfig.focusOnShow = config_.windowVisible;
  window_ = windowManager_->createWindow(windowConfig);

  GLFWwindow* nativeWindow = window_->getNativeWindow();
#ifdef _WIN32
  if (windowConfig.visible && windowConfig.decorated) {
    const BOOL followDarkMode = TRUE;
    (void)DwmSetWindowAttribute(glfwGetWin32Window(nativeWindow),
                                DWMWA_USE_IMMERSIVE_DARK_MODE, &followDarkMode,
                                sizeof(followDarkMode));
  }
#endif
  inputManager_ = std::make_unique<container::window::InputManager>();
  inputManager_->setWindow(nativeWindow);
  windowInputBridge_ = std::make_unique<container::renderer::WindowInputBridge>(
      nativeWindow, *inputManager_, framebufferResized_);

  onInitWindow();
}

void Application::initVulkan() {
  const container::renderer::VulkanContextInitializer ctxInit{makeVulkanContextOptions(config_)};
  auto* nativeWindow = window_ ? window_->getNativeWindow() : nullptr;
  const auto windowExtensions = windowManager_ ? windowManager_->getRequiredInstanceExtensions()
                                                : std::vector<const char*>{};
  vulkanContext_ = std::make_unique<container::renderer::VulkanContext>(
      ctxInit.initialize(windowExtensions, window_.get()),
      config_.enableValidationLayers);

  auto& ctx = vulkanContext_->result();
  if (config_.automaticRaySurfaceBudget &&
      config_.ddgi.surfaceBudgetBytes ==
          container::renderer::kFallbackRaySurfaceBudgetBytes) {
    const auto physicalDevice = ctx.deviceWrapper->physicalDevice();
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memory);
    uint64_t localHeapBytes = 0;
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
      const auto &heap = memory.memoryHeaps[i];
      if (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
        localHeapBytes = std::max(localHeapBytes, uint64_t(heap.size));
    }
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    config_.ddgi.surfaceBudgetBytes =
        container::renderer::defaultRaySurfaceBudgetBytes(
            localHeapBytes, properties.limits.maxStorageBufferRange);
    config_.ddgi.adaptiveSurfaceBudget = true;
    constexpr uint64_t bytesPerMiB = 1024 * 1024;
    container::log::ContainerLogger::instance().renderer()->info(
        "Automatic ray surface budget: {} MiB (largest device-local heap: {} MiB)",
        config_.ddgi.surfaceBudgetBytes / bytesPerMiB,
        localHeapBytes / bytesPerMiB);
  }

  if (config_.resetNativeRayCache && !config_.nativeRayCacheDirectory.empty()) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(ctx.deviceWrapper->physicalDevice(), &properties);
    const auto cacheFile = container::util::pipelineCacheFile(
        config_.nativeRayCacheDirectory, container::gpu::pipelineCacheCompatibility(properties));
    if (!container::util::resetPipelineCache(cacheFile)) {
      container::log::ContainerLogger::instance().renderer()->warn(
          "Could not reset the native ray pipeline cache at {}. Persistence is disabled for this run.",
          container::util::pathToUtf8(cacheFile));
      config_.nativeRayCacheDirectory.clear();
    }
  }

  pipelineManager_ = std::make_unique<container::gpu::PipelineManager>(
      ctx.deviceWrapper->device());

  if (config_.offscreenCapture) {
    swapChainManager_ = std::make_unique<container::gpu::SwapChainManager>(
        ctx.deviceWrapper->physicalDevice(), ctx.deviceWrapper->device(),
        VkExtent2D{config_.windowWidth, config_.windowHeight}, config_.maxFramesInFlight);
  } else {
    swapChainManager_ = std::make_unique<container::gpu::SwapChainManager>(
        window_.get(), ctx.deviceWrapper->physicalDevice(), ctx.deviceWrapper->device(), ctx.surface,
        ctx.deviceWrapper->queueFamilyIndices(), ctx.deviceWrapper->swapchainMaintenance1Enabled(),
        config_.maxFramesInFlight);
  }
  swapChainManager_->initialize();

  commandBufferManager_ = std::make_unique<container::renderer::CommandBufferManager>(
      ctx.deviceWrapper,
      ctx.deviceWrapper->queueFamilyIndices().graphicsFamily.value());

  allocationManager_ = std::make_unique<container::gpu::AllocationManager>();
  allocationManager_->initialize(
      ctx.instance,
      ctx.deviceWrapper->physicalDevice(),
      ctx.deviceWrapper->device(),
      ctx.deviceWrapper->graphicsQueue(),
      commandBufferManager_->pool(), config_);
  allocationManager_->setTextureCompressionFeatures(ctx.deviceWrapper->enabledFeatures());

  renderer_ = std::make_unique<container::renderer::RendererFrontend>(
      container::renderer::RendererFrontendCreateInfo{
          .ctx                  = &ctx,
          .pipelineManager      = pipelineManager_.get(),
          .allocationManager    = allocationManager_.get(),
          .swapChainManager     = swapChainManager_.get(),
          .commandBufferManager = commandBufferManager_.get(),
          .config               = &config_,
          .nativeWindow         = nativeWindow,
          .inputManager         = inputManager_.get()});
  renderer_->initialize();
  renderer_->startGfxCapture();

  onInitVulkan();
}

void Application::mainLoop() {
  if (!config_.sensorGltfLabelTemplate.empty()) {
    renderer_->settlePendingModelLoads();
    renderer_->writeGltfSensorLabelTemplate(config_.sensorGltfLabelTemplate);
    onMainLoop();
    return;
  }
  if (config_.sensorCameraPlayback) {
    sensorCameraCaptureLoop();
    return;
  }
  if (!config_.screenshotCapturePath.empty() ||
      !config_.temporalCaptureSequencePath.empty()) {
    screenshotCaptureLoop();
    return;
  }

  lastFrameTimeSeconds_ = windowManager_->getTime();
  uint64_t captureTick = 0;
  while (!window_->shouldClose()) {
    const double now = windowManager_->getTime();
    // Resource commits may present their own loading frames. Avoid applying
    // their entire elapsed duration to camera motion on the next normal tick.
    const float dt = std::min(static_cast<float>(now - lastFrameTimeSeconds_), 0.1f);
    lastFrameTimeSeconds_ = now;

    window_->pollEvents();
    renderer_->processInput(dt);
    renderer_->gfxCaptureTick(++captureTick, false);
    renderer_->drawFrame(framebufferResized_);
    if (renderer_->gfxCaptureComplete()) break;
  }
  container::gpu::requireVkSuccess(
      vkDeviceWaitIdle(vulkanContext_->result().deviceWrapper->device()),
      "Could not retire the last editor frames");

  if (!config_.sceneExportPath.empty())
    renderer_->saveSceneModel(std::filesystem::u8path(config_.sceneExportPath), config_.sceneExportKeepLinks);

  onMainLoop();
}

void Application::screenshotCaptureLoop() {
  std::optional<container::temporal::CaptureSequence> sequence;
  if (!config_.temporalCaptureSequencePath.empty()) {
    std::ifstream stream(config_.temporalCaptureSequencePath);
    if (!stream)
      throw std::runtime_error("Cannot open capture sequence");
    sequence.emplace(nlohmann::json::parse(stream));
    if (sequence->hasTelemetryFrames() && config_.screenshotCapturePath.empty())
      throw std::invalid_argument("Capture telemetry frames require a screenshot output path");
  }
  bool minimized = false;
  bool resizePending = false;
  std::optional<VkFormat> requestedSwapchainFormat;
  const uint32_t captureFrame =
      sequence ? sequence->frameCount
               : std::max(config_.screenshotCaptureFrame,
               config_.screenshotWarmupFrames + 1u);
  const auto& sampleSeries = config_.pathSampleSeries;
  const bool captureSampleSeries = !sampleSeries.empty();
  auto checkpoint = sampleSeries.begin();
  uint32_t seriesSamples = 0;
  const float fixedDt = config_.screenshotFixedTimestepSeconds > 0.0f
                            ? config_.screenshotFixedTimestepSeconds
                            : 1.0f / 60.0f;
  const bool scriptedViewport = sequence && (sequence->hasViewportPointer() || sequence->hasNodeGizmo());
  // Unattended captures should not issue a synchronous hover readback for the
  // desktop cursor. Explicit capture events still drive viewport interaction.
  const bool useLiveViewportInput = config_.windowVisible && config_.enableGui && !scriptedViewport;

  for (uint32_t frameNumber = 1; (!window_ || !window_->shouldClose()) &&
       (captureSampleSeries ? checkpoint != sampleSeries.end() : frameNumber <= captureFrame);
       ++frameNumber) {
    if (window_)
      window_->pollEvents();
    renderer_->processInput(captureSampleSeries ? 0.0f : fixedDt, useLiveViewportInput);
    bool skip = false;
    bool waitForComfyUi = false;
    std::optional<glm::uvec2> depthProbe;
    std::optional<container::temporal::CaptureViewportPointer> viewportPointer;
    const bool sequenceImageThisFrame = sequence && sequence->captures(frameNumber);
    const bool telemetryThisFrame = sequence && sequence->capturesTelemetry(frameNumber);
    if (sequence) {
      const auto sample = sequence->sample(frameNumber);
      if (!window_ && (sample.event.minimized || sample.event.swapchainFormat ||
                       sample.event.acquireOutOfDate || sample.event.presentSuboptimal))
        throw std::invalid_argument("Window and swapchain events require a windowed capture");
      const bool minimizedThisFrame = sample.event.minimized.value_or(minimized);
      skip = sample.event.skip || minimizedThisFrame;
      if (skip && !config_.screenshotCapturePath.empty() && (sequenceImageThisFrame || telemetryThisFrame)) {
        const char* reason = minimizedThisFrame ? "the window is minimized" : "the frame is skipped";
        throw std::runtime_error("Cannot record capture frame " + std::to_string(frameNumber) + " while " + reason + ".");
      }
      renderer_->applyTemporalCapture(sample);
      waitForComfyUi = sample.event.comfyUi && sample.event.comfyUi->wait;
      depthProbe = sample.event.depthProbe;
      viewportPointer = sample.event.viewportPointer;
      if (sample.event.minimized) {
        minimized = *sample.event.minimized;
        if (minimized)
          window_->iconify();
        else
          window_->restore();
      }
      if (sample.event.resize) {
        if (window_) {
          window_->setSize(static_cast<int>(sample.event.resize->x),
                           static_cast<int>(sample.event.resize->y));
          window_->pollEvents();
          resizePending = true;
        } else {
          renderer_->resizeOffscreen({sample.event.resize->x, sample.event.resize->y});
        }
      }
      if (sample.event.swapchainFormat)
        requestedSwapchainFormat = captureSwapchainFormat(*sample.event.swapchainFormat);
      if (!minimized && (resizePending || requestedSwapchainFormat)) {
        renderer_->handleResize(requestedSwapchainFormat);
        requestedSwapchainFormat.reset();
        resizePending = false;
        framebufferResized_ = false;
      }
    }
    if (skip && viewportPointer)
      throw std::runtime_error("Cannot dispatch a viewport pointer on a skipped capture frame");
    if (waitForComfyUi) {
      using namespace std::chrono_literals;
      if (skip) throw std::runtime_error("Cannot wait for ComfyUI on a skipped capture frame");
      const auto deadline = std::chrono::steady_clock::now() + 30s;
      while (renderer_->comfyUiCapturePending()) {
        if (window_)
          window_->pollEvents();
        if ((window_ && window_->shouldClose()) || std::chrono::steady_clock::now() >= deadline)
          throw std::runtime_error("Capture timed out waiting for ComfyUI");
        renderer_->drawFrame(framebufferResized_);
        std::this_thread::sleep_for(10ms);
      }
    }
    // Fixed timesteps can render much faster than wall time. Settle the
    // requested volume frame before advancing a deterministic capture tick.
    if (!skip && config_.vdbSequenceAsync)
      renderer_->settlePendingModelLoads();
    renderer_->gfxCaptureTick(frameNumber, skip);
    if (skip)
      continue;
    std::filesystem::path capturePath;
    std::optional<uint32_t> sampleTarget;
    std::optional<util::CaptureOutputBundle> captureOutput;
    if (checkpoint != sampleSeries.end()) {
      seriesSamples += std::min(config_.pathSamplesPerFrame, *checkpoint - seriesSamples);
      if (seriesSamples == *checkpoint) {
        sampleTarget = *checkpoint;
        ++checkpoint;
      }
    }
    const bool captureThisFrame = captureSampleSeries ? sampleTarget.has_value()
        : sequence ? sequenceImageThisFrame : frameNumber == captureFrame;
    if ((captureThisFrame || telemetryThisFrame) &&
        !config_.screenshotCapturePath.empty()) {
      capturePath = container::util::pathFromUtf8(config_.screenshotCapturePath);
      if (sampleTarget || (sequence && frameNumber != captureFrame)) {
        std::ostringstream suffix;
        if (sampleTarget)
          suffix << ".samples-" << std::setw(8) << std::setfill('0') << *sampleTarget;
        else
          suffix << ".frame-" << std::setw(4) << std::setfill('0') << frameNumber;
        auto filename = capturePath.stem();
        filename += suffix.str();
        filename += capturePath.extension();
        capturePath.replace_filename(filename);
      }
      if (captureThisFrame && (sampleTarget || config_.screenshotSceneData))
        captureOutput.emplace(capturePath, config_.screenshotSceneData ? "scene data capture" : "reference checkpoint");
      if (captureThisFrame)
        renderer_->requestScreenshot(
            captureOutput ? captureOutput->stagedImage() : capturePath,
            config_.screenshotViewportOnly, sampleTarget, config_.screenshotSceneData);
    }
    bool submitted = false;
    for (uint32_t retry = 0; retry < 4 && !submitted; ++retry)
      submitted = renderer_->drawFrame(framebufferResized_);
    if (!submitted)
      throw std::runtime_error(
          "Capture could not submit after swapchain recovery");
    if (viewportPointer)
      renderer_->applyCaptureViewportPointer(*viewportPointer);
    if (captureOutput) {
      const auto& stagedImage = captureOutput->stagedImage();
      renderer_->writeCaptureTelemetry(captureTelemetryPath(stagedImage), depthProbe, sampleTarget);
      std::vector<std::pair<fs::path, fs::path>> companions{
          {captureMetadataPath(stagedImage), captureMetadataPath(capturePath)},
          {captureTelemetryPath(stagedImage), captureTelemetryPath(capturePath)}};
      if (config_.screenshotSceneData) {
        companions.emplace_back(renderer::sceneDataLookupPath(stagedImage), renderer::sceneDataLookupPath(capturePath));
        companions.emplace_back(renderer::sceneDataExrPath(stagedImage), renderer::sceneDataExrPath(capturePath));
      }
      captureOutput->publish(companions);
    } else if (!capturePath.empty()) {
      renderer_->writeCaptureTelemetry(captureTelemetryPath(capturePath), depthProbe);
    }
    if (renderer_->gfxCaptureComplete()) break;
  }
  vkDeviceWaitIdle(vulkanContext_->result().deviceWrapper->device());
  if (checkpoint != sampleSeries.end())
    throw std::runtime_error("Reference sample series ended before all checkpoints were exported");

  if (!config_.sceneExportPath.empty())
    renderer_->saveSceneModel(std::filesystem::u8path(config_.sceneExportPath), config_.sceneExportKeepLinks);

  onMainLoop();
}

void Application::cleanup() {
  if (window_ && window_->shouldClose()) window_->hide();
  onCleanup();

  renderer_.reset();
  allocationManager_.reset();
  commandBufferManager_.reset();
  pipelineManager_.reset();
  swapChainManager_.reset();

  if (vulkanContext_) {
    vulkanContext_->result().deviceWrapper.reset();
    vulkanContext_.reset();
  }

  windowInputBridge_.reset();
  inputManager_.reset();
  window_.reset();
  windowManager_.reset();
}

// ---------------------------------------------------------------------------
// Virtual override points — default implementations are no-ops.
// ---------------------------------------------------------------------------

void Application::onInitWindow() {}
void Application::onInitVulkan() {}
void Application::onMainLoop() {}
void Application::onCleanup() {}

}  // namespace container::app
