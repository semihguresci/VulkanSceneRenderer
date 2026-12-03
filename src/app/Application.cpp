#include "Container/app/Application.h"

#include "Container/renderer/temporal/TemporalCapture.h"
#include <fstream>
#include <iomanip>
#include <sstream>

#include "Container/common/CommonGLFW.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/AtomicFile.h"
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
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/platform/WindowInputBridge.h"
#include "Container/renderer/resources/CommandBufferManager.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#include <dwmapi.h>
#else
#include <sys/file.h>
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

[[noreturn]] void capturePublicationError(const fs::path& path,
                                             std::string_view reason, bool sceneData) {
  const std::string_view label = sceneData ? "Cannot publish scene data capture at "
                                          : "Cannot publish reference checkpoint at ";
  throw std::runtime_error(std::string(label) +
      container::util::pathToUtf8(path) + ": " + std::string(reason));
}

class CapturePublicationLock {
public:
  CapturePublicationLock(const fs::path& image, bool sceneData) {
#ifdef _WIN32
    auto name = fs::path(".");
    name += image.filename();
    name += ".container-lock";
    const auto lockPath = image.parent_path() / name;
    handle_ = CreateFileW(lockPath.c_str(), GENERIC_READ | DELETE, 0, nullptr,
                          CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                          nullptr);
    if (handle_ == INVALID_HANDLE_VALUE)
      capturePublicationError(lockPath,
          std::system_category().message(static_cast<int>(GetLastError())), sceneData);
#else
    const auto parent = image.parent_path().empty() ? fs::path(".") : image.parent_path();
    // Lock the directory inode so there is no lock file to retire.
    fd_ = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd_ < 0)
      capturePublicationError(parent, std::system_category().message(errno), sceneData);
    int result;
    do {
      result = ::flock(fd_, LOCK_EX);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
      const int error = errno;
      ::close(fd_);
      capturePublicationError(parent, std::system_category().message(error), sceneData);
    }
#endif
  }

  CapturePublicationLock(const CapturePublicationLock&) = delete;
  CapturePublicationLock& operator=(const CapturePublicationLock&) = delete;

  ~CapturePublicationLock() {
#ifdef _WIN32
    CloseHandle(handle_);
#else
    ::close(fd_);
#endif
  }

private:
#ifdef _WIN32
  HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
  int fd_ = -1;
#endif
};

class CaptureOutputBundle {
public:
  CaptureOutputBundle(const fs::path& image, bool sceneData)
      : image_(image), sceneData_(sceneData) {
    std::error_code error;
    const auto parent = image.parent_path();
    if (!parent.empty()) {
      fs::create_directories(parent, error);
      if (error)
        capturePublicationError(parent, error.message(), sceneData_);
    }
    static std::atomic<uint64_t> serial{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
      staging_ = parent / (".container-checkpoint-" + std::to_string(stamp) + "-" +
                           std::to_string(serial.fetch_add(1)));
      stagedImage_ = staging_ / "checkpoint.exr";
      if (fs::create_directory(staging_, error))
        return;
      if (error && error != std::errc::file_exists)
        capturePublicationError(staging_, error.message(), sceneData_);
    }
    capturePublicationError(image, "cannot reserve a staging directory", sceneData_);
  }

  CaptureOutputBundle(const CaptureOutputBundle&) = delete;
  CaptureOutputBundle& operator=(const CaptureOutputBundle&) = delete;

  ~CaptureOutputBundle() {
    if (!keepRecoveryFiles_) {
      std::error_code ignored;
      fs::remove_all(staging_, ignored);
    }
  }

  const fs::path& stagedImage() const { return stagedImage_; }

  void publish() {
    const CapturePublicationLock lock(image_, sceneData_);
    struct File {
      fs::path source;
      fs::path destination;
      fs::path backup;
      bool existed = false;
    };
    // A failed EXR replacement leaves the original image in place. Publish it
    // only after its companion files are installed, retaining their old versions until then.
    std::vector<File> files{
        File{captureMetadataPath(stagedImage_), captureMetadataPath(image_),
             staging_ / "previous.capture.json"},
        File{captureTelemetryPath(stagedImage_), captureTelemetryPath(image_),
             staging_ / "previous.telemetry.json"}};
    if (sceneData_) {
      files.push_back({renderer::sceneDataLookupPath(stagedImage_), renderer::sceneDataLookupPath(image_),
                       staging_ / "previous.data.json"});
      files.push_back({renderer::sceneDataExrPath(stagedImage_), renderer::sceneDataExrPath(image_),
                       staging_ / "previous.data.exr"});
    }
    files.push_back({stagedImage_, image_, {}});
    for (auto& file : files) {
      std::error_code error;
      const auto status = fs::symlink_status(file.destination, error);
      if (error && error != std::errc::no_such_file_or_directory)
        capturePublicationError(file.destination, error.message(), sceneData_);
      file.existed = fs::exists(status);
      if (file.existed && !fs::is_regular_file(status) && !fs::is_symlink(status))
        capturePublicationError(file.destination, "destination is not a regular file", sceneData_);
    }
    for (const auto& file : files) {
      if (file.existed && !file.backup.empty()) {
        std::error_code error;
        fs::copy(file.destination, file.backup, fs::copy_options::copy_symlinks, error);
        if (error)
          capturePublicationError(file.destination, error.message(), sceneData_);
      }
    }

    size_t published = 0;
    try {
      for (; published < files.size(); ++published) {
        const auto& file = files[published];
        container::util::replaceFileAtomically(file.source, file.destination);
      }
    } catch (const std::exception& error) {
      const auto& failed = files[published].destination;
      while (published > 0) {
        const auto& file = files[--published];
        if (file.existed) {
          try {
            container::util::replaceFileAtomically(file.backup, file.destination);
          } catch (const std::exception&) {
            keepRecoveryFiles_ = true;
          }
        } else {
          std::error_code removalError;
          fs::remove(file.destination, removalError);
          keepRecoveryFiles_ |= bool(removalError);
        }
      }
      if (keepRecoveryFiles_)
        capturePublicationError(failed, std::string(error.what()) +
            ". Rollback failed. Recovery files remain in " +
            container::util::pathToUtf8(staging_), sceneData_);
      capturePublicationError(failed, error.what(), sceneData_);
    }
  }

private:
  fs::path image_;
  fs::path staging_;
  fs::path stagedImage_;
  bool sceneData_ = false;
  bool keepRecoveryFiles_ = false;
};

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
  if (config_.sensorHeadless) {
    if ((!config_.sensorCameraPlayback && config_.sensorGltfLabelTemplate.empty()) ||
        config_.enableGui || config_.gfxrecon.enabled())
      throw std::invalid_argument("Offscreen Vulkan capture requires a sensor job with no editor UI or live GPU recording");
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
  const container::renderer::VulkanContextInitializer ctxInit{config_};
  auto* nativeWindow = window_ ? window_->getNativeWindow() : nullptr;
  const auto windowExtensions = windowManager_ ? windowManager_->getRequiredInstanceExtensions()
                                                : std::vector<const char*>{};
  vulkanContext_ = std::make_unique<container::renderer::VulkanContext>(
      ctxInit.initialize(windowExtensions, nativeWindow),
      config_.enableValidationLayers);

  auto& ctx = vulkanContext_->result();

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

  if (config_.sensorHeadless) {
    swapChainManager_ = std::make_unique<container::gpu::SwapChainManager>(
        ctx.deviceWrapper->physicalDevice(), ctx.deviceWrapper->device(),
        VkExtent2D{config_.windowWidth, config_.windowHeight}, config_.maxFramesInFlight);
  } else {
    swapChainManager_ = std::make_unique<container::gpu::SwapChainManager>(
        nativeWindow, ctx.deviceWrapper->physicalDevice(), ctx.deviceWrapper->device(), ctx.surface,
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

  for (uint32_t frameNumber = 1; !window_->shouldClose() &&
       (captureSampleSeries ? checkpoint != sampleSeries.end() : frameNumber <= captureFrame);
       ++frameNumber) {
    window_->pollEvents();
    renderer_->processInput(captureSampleSeries ? 0.0f : fixedDt, useLiveViewportInput);
    bool skip = false;
    bool waitForComfyUi = false;
    std::optional<glm::uvec2> depthProbe;
    std::optional<container::temporal::CaptureViewportPointer> viewportPointer;
    if (sequence) {
      const auto sample = sequence->sample(frameNumber);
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
        window_->setSize(static_cast<int>(sample.event.resize->x),
                         static_cast<int>(sample.event.resize->y));
        window_->pollEvents();
        resizePending = true;
      }
      if (sample.event.swapchainFormat)
        requestedSwapchainFormat = captureSwapchainFormat(*sample.event.swapchainFormat);
      if (!minimized && (resizePending || requestedSwapchainFormat)) {
        renderer_->handleResize(requestedSwapchainFormat);
        requestedSwapchainFormat.reset();
        resizePending = false;
        framebufferResized_ = false;
      }
      skip = sample.event.skip || minimized;
    }
    if (skip && viewportPointer)
      throw std::runtime_error("Cannot dispatch a viewport pointer on a skipped capture frame");
    if (waitForComfyUi) {
      using namespace std::chrono_literals;
      if (skip) throw std::runtime_error("Cannot wait for ComfyUI on a skipped capture frame");
      const auto deadline = std::chrono::steady_clock::now() + 30s;
      while (renderer_->comfyUiCapturePending()) {
        window_->pollEvents();
        if (window_->shouldClose() || std::chrono::steady_clock::now() >= deadline)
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
    std::optional<CaptureOutputBundle> captureOutput;
    if (checkpoint != sampleSeries.end()) {
      seriesSamples += std::min(config_.pathSamplesPerFrame, *checkpoint - seriesSamples);
      if (seriesSamples == *checkpoint) {
        sampleTarget = *checkpoint;
        ++checkpoint;
      }
    }
    const bool captureThisFrame = captureSampleSeries ? sampleTarget.has_value()
        : sequence ? sequence->captures(frameNumber) : frameNumber == captureFrame;
    const bool telemetryThisFrame =
        sequence && sequence->capturesTelemetry(frameNumber);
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
        captureOutput.emplace(capturePath, config_.screenshotSceneData);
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
      renderer_->writeCaptureTelemetry(
          captureTelemetryPath(captureOutput->stagedImage()), depthProbe, sampleTarget);
      captureOutput->publish();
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
