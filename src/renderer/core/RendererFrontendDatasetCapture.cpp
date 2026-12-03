#include "Container/renderer/core/RendererFrontend.h"

#include "Container/capture/LocalCapture.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/DatasetCaptureOverlays.h"
#include "Container/utility/DatasetCaptureReview.h"
#include "Container/utility/DatasetRecipeDocument.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/TextureImageData.h"
#include "../../capture/CaptureBatchState.h"

#include <imgui_impl_vulkan.h>

#include <chrono>
#include <future>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Command = ui::DatasetCaptureRequest::Command;
using Channel = dataset::CaptureReviewChannel;
using Ranges = std::shared_ptr<const std::vector<ui::CaptureSampleRange>>;
using Frame = std::shared_ptr<const dataset::CaptureReviewFrame>;
using Overlays = std::shared_ptr<const dataset::CaptureReviewOverlays>;
using Clock = std::chrono::steady_clock;

template<class T>
bool ready(std::future<T>& future) {
  return future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

std::string memberString(const Json& value, const char* name) {
  const auto found = value.find(name);
  return found != value.end() && found->is_string() ? found->get<std::string>() : std::string{};
}

std::string failureMessage(const std::exception& error) {
  if (const auto* captureError = dynamic_cast<const capture::CaptureError*>(&error))
    return std::string(capture::errorCodeName(captureError->code())) + ": " + error.what();
  return error.what();
}

struct BatchProgress {
  std::string phase, current, diagnostic;
  fs::path log;
  uint32_t completed{}, total{};
  bool cancelRequested{};
};

BatchProgress batchProgress(const Json& value, uint32_t total, const fs::path& output) {
  BatchProgress result{.phase = value.at("state").get<std::string>(), .current = memberString(value, "current"),
                       .completed = value.at("completed").get<uint32_t>(), .total = total};
  if (!result.current.empty()) result.log = capture::detail::logPath(output, result.current);
  if (const auto diagnostic = value.find("diagnostic"); diagnostic != value.end() && diagnostic->is_object()) {
    result.diagnostic = memberString(*diagnostic, "message");
    if (const auto sample = memberString(*diagnostic, "sampleId"); !sample.empty()) {
      result.current = sample;
      result.log = capture::detail::logPath(output, sample);
    }
  }
  return result;
}

struct BatchView {
  BatchProgress progress;
  Ranges ranges;
  bool headless{true};
};

BatchView readBatchView(const fs::path& output) {
  const auto [manifest, progress] = capture::detail::readBatch(output);
  auto ranges = std::make_shared<std::vector<ui::CaptureSampleRange>>();
  ranges->reserve(manifest.at("sources").size());
  uint32_t first = 0;
  for (const auto& source : manifest.at("sources")) {
    const auto count = source.at("sampleCount").get<uint32_t>();
    ranges->push_back({first, count, source.at("id").get<std::string>()});
    first += count;
  }
  auto view = batchProgress(progress, manifest.at("sampleCount").get<uint32_t>(), output);
  view.cancelRequested = capture::detail::cancellationPending(output, progress);
  return {std::move(view), std::move(ranges), manifest.value("captureTarget", "window") == "offscreen"};
}

struct JobMailbox {
  std::mutex mutex;
  std::optional<BatchProgress> latest;
  Ranges ranges;
};

struct JobResult {
  std::optional<BatchView> checkpoint;
  std::string error;
};

JobResult runJob(const fs::path& recipe, const fs::path& output, const capture::Options& options,
                 capture::RunMode mode, std::stop_token stop, JobMailbox& mailbox) {
  JobResult result;
  bool checkpointCreated = mode == capture::RunMode::Resume;
  bool haveRanges = checkpointCreated;
  try {
    capture::runBatch(recipe, output, options, mode, stop, [&](const capture::Progress& progress) {
      auto status = batchProgress(Json::parse(progress.json), progress.total, output);
      Ranges ranges;
      checkpointCreated = true;
      if (!haveRanges) {
        // The committed checkpoint can be inspected later if a concurrent
        // reader briefly prevents opening it. Progress display must not stop capture.
        try { ranges = readBatchView(output).ranges; }
        catch (const std::exception&) {}
        haveRanges = static_cast<bool>(ranges);
      }
      const std::lock_guard lock(mailbox.mutex);
      mailbox.latest = std::move(status);
      if (ranges) mailbox.ranges = std::move(ranges);
    });
  } catch (const std::exception& error) {
    result.error = failureMessage(error);
  }
  if (checkpointCreated) {
    try { result.checkpoint = readBatchView(output); }
    catch (const std::exception& error) {
      if (result.error.empty()) result.error = failureMessage(error);
    }
  }
  return result;
}

fs::path captureRenderer() {
#ifdef _WIN32
  return util::executableDirectory() / "VulkanSceneRenderer.exe";
#else
  return util::executableDirectory() / "VulkanSceneRenderer";
#endif
}

struct ReviewResult {
  uint64_t revision{};
  uint32_t recordingCount{};
  Frame frame;
  Overlays overlays;
  std::string frameError, overlaysError;
};

ReviewResult loadReview(uint64_t revision, const fs::path& directory, uint32_t ordinal,
                        const std::string& sampleId, const fs::path& annotations, Frame reuse) {
  ReviewResult result{.revision = revision, .frame = std::move(reuse)};
  try {
    if (sampleId.empty()) result.recordingCount = dataset::captureReviewFrameCount(directory);
    if (!result.frame) {
      auto source = directory;
      if (!sampleId.empty()) {
        static_cast<void>(capture::readSample(directory, sampleId));
        source = capture::detail::samplePath(directory, sampleId);
        ordinal = 0;
      }
      result.frame = std::make_shared<dataset::CaptureReviewFrame>(dataset::loadCaptureReviewFrame(source, ordinal, sampleId));
    }
  } catch (const std::exception& error) {
    result.frameError = failureMessage(error);
    return result;
  }
  if (!annotations.empty()) {
    try {
      result.overlays = std::make_shared<dataset::CaptureReviewOverlays>(dataset::loadCaptureReviewOverlays(annotations, *result.frame));
    } catch (const std::exception& error) {
      result.overlaysError = failureMessage(error);
    }
  }
  return result;
}

struct ReviewTexture {
  using Lease = gpu::AllocationManager::TextureAllocationLease;
  std::shared_ptr<const Lease> lease;
  VkDescriptorSet descriptor{VK_NULL_HANDLE};

  void upload(gpu::AllocationManager& allocator, const std::vector<std::byte>& pixels,
              uint32_t width, uint32_t height, VkFormat format, const char* name) {
    material::TextureImageData image{.format = format, .mips = {{width, height, pixels}}};
    auto allocations = allocator.beginTextureAllocationBatch();
    const auto texture = allocator.createTextureFromImageData(name, image);
    auto allocation = allocations.commit();
    auto handle = ImGui_ImplVulkan_AddTexture(texture.imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (handle == VK_NULL_HANDLE) throw std::runtime_error("Cannot allocate the dataset review texture");
    lease = std::move(allocation);
    descriptor = handle;
  }

  void retire() {
    if (descriptor != VK_NULL_HANDLE) ImGui_ImplVulkan_RemoveTexture(descriptor);
    descriptor = VK_NULL_HANDLE;
    lease.reset();
  }
};

} // namespace

struct RendererFrontend::DatasetCaptureSession {
  fs::path recipe, output;
  BatchView job;
  std::string jobStatus;
  std::stop_source jobStop;
  std::shared_ptr<JobMailbox> mailbox;
  std::future<JobResult> worker;
  std::future<BatchView> inspect;
  fs::path inspectOutput;
  std::optional<fs::path> pendingOpen;
  Clock::time_point nextPoll{};
  bool opening{}, cancelling{}, cancelRemote{};

  fs::path reviewDirectory, annotationsDirectory;
  Ranges reviewRanges;
  bool fromBatch{};
  uint32_t frameCount{}, selected{};
  Channel channel{Channel::Rgb};
  uint64_t revision{}, scheduled{};
  std::future<ReviewResult> reviewWorker;
  Frame frame;
  Overlays overlays;
  std::string reviewStatus, annotationsStatus;
  ReviewTexture image, mask;
  std::weak_ptr<const dataset::CaptureReviewFrame> uploadedFrame;
  std::weak_ptr<const dataset::CaptureReviewOverlays> uploadedOverlays;
  Channel uploadedChannel{Channel::Rgb};

  [[nodiscard]] bool running() const { return worker.valid() || job.progress.phase == "running"; }
  [[nodiscard]] bool canResume() const {
    const auto& phase = job.progress.phase;
    return job.ranges && !running() && (phase == "ready" || phase == "cancelled" || phase == "interrupted" || phase == "failed");
  }
  void inspectBatch(fs::path directory, bool open, bool requestCancel = false) {
    inspectOutput = std::move(directory);
    opening = open;
    inspect = std::async(std::launch::async, [path = inspectOutput, requestCancel] {
      if (requestCancel) static_cast<void>(capture::cancelBatch(path));
      return readBatchView(path);
    });
  }

  void start(const ui::DatasetCaptureRequest& request) {
    if (worker.valid() || inspect.valid() || pendingOpen) return;
    if (request.recipe.empty() || request.directory.empty())
      throw std::invalid_argument("Choose a recipe file and a batch output directory.");
    const auto mode = request.command == Command::Resume ? capture::RunMode::Resume : capture::RunMode::New;
    const auto path = fs::absolute(request.directory).lexically_normal();
    if (mode == capture::RunMode::Resume && (!canResume() || path != output))
      throw std::invalid_argument("Open the interrupted batch before resuming it.");
    if (mode == capture::RunMode::New && running())
      throw std::invalid_argument("Stop the current capture or open another batch before starting.");
    recipe = fs::absolute(request.recipe).lexically_normal();
    output = path;
    if (mode == capture::RunMode::New) job = {};
    jobStatus.clear();
    job.progress.phase = "starting";
    cancelling = false;
    jobStop = std::stop_source{};
    mailbox = std::make_shared<JobMailbox>();
    const capture::Options options{.renderer = captureRenderer(), .headless = job.headless};
    worker = std::async(std::launch::async, [recipe = recipe, output = output, options, mode,
                                           stop = jobStop.get_token(), mailbox = mailbox] {
      return runJob(recipe, output, options, mode, stop, *mailbox);
    });
  }

  void pollJob() {
    if (worker.valid()) {
      const std::lock_guard lock(mailbox->mutex);
      if (mailbox->latest) job.progress = std::move(*std::exchange(mailbox->latest, std::nullopt));
      if (mailbox->ranges) job.ranges = std::exchange(mailbox->ranges, {});
    }
    if (ready(worker)) {
      auto result = worker.get();
      mailbox.reset();
      if (result.checkpoint) job = std::move(*result.checkpoint);
      else if (!result.error.empty()) job.progress.phase = "failed";
      jobStatus = std::move(result.error);
      cancelling = false;
    }
    if (ready(inspect)) {
      const auto open = std::exchange(opening, false);
      try {
        job = inspect.get();
        if (open) output = std::move(inspectOutput);
        cancelling = cancelRemote || job.progress.cancelRequested;
        jobStatus.clear();
      } catch (const std::exception& error) {
        jobStatus = failureMessage(error);
        cancelling = cancelRemote;
      }
    }
  }

  void selectFrame(uint32_t ordinal) {
    selected = ordinal;
    frame.reset();
    overlays.reset();
    reviewStatus.clear();
    annotationsStatus.clear();
    ++revision;
  }

  void openReview(fs::path directory, bool batchSource) {
    reviewDirectory = std::move(directory);
    fromBatch = batchSource;
    reviewRanges = fromBatch ? job.ranges : Ranges{};
    frameCount = fromBatch ? job.progress.completed : 0;
    annotationsDirectory.clear();
    selectFrame(0);
  }

  void pollReview() {
    if (fromBatch && reviewDirectory == output && job.ranges) {
      const bool firstAvailable = frameCount == 0 && job.progress.completed > 0;
      reviewRanges = job.ranges;
      frameCount = job.progress.completed;
      if (firstAvailable) selectFrame(0);
    }
    if (ready(reviewWorker)) {
      auto result = reviewWorker.get();
      if (result.revision == revision) {
        if (!fromBatch) frameCount = result.recordingCount;
        frame = std::move(result.frame);
        overlays = std::move(result.overlays);
        reviewStatus = std::move(result.frameError);
        annotationsStatus = std::move(result.overlaysError);
        if (frame && frame->images[static_cast<std::size_t>(channel)].empty()) channel = Channel::Rgb;
      }
    }
    if (reviewWorker.valid() || scheduled == revision || reviewDirectory.empty() || (fromBatch && !frameCount)) return;
    scheduled = revision;
    const auto id = fromBatch && reviewRanges ? ui::captureSampleId(*reviewRanges, selected) : std::string{};
    reviewWorker = std::async(std::launch::async, loadReview, revision, reviewDirectory, selected, id, annotationsDirectory, frame);
  }
};

void RendererFrontend::processDatasetCapture() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  auto requests = gui.consumeDatasetCaptureRequests();
  const bool startupReview = !datasetCapture_ && !svc_.config.reviewDatasetDirectory.empty();
  if (!datasetCapture_ && !startupReview && requests.empty() && !gui.captureJobsVisible() && !gui.datasetReviewVisible()) return;
  if (!datasetCapture_) datasetCapture_ = std::make_shared<DatasetCaptureSession>();
  auto& state = *datasetCapture_;
  if (startupReview) {
    state.openReview(svc_.config.reviewDatasetDirectory, false);
    state.annotationsDirectory = svc_.config.reviewAnnotationsDirectory;
    gui.setDatasetReviewVisible(true);
  }
  state.pollJob();

  for (const auto& request : requests) {
    const auto command = request.command;
    try {
      switch (command) {
      case Command::Start:
      case Command::Resume:
        state.start(request);
        break;
      case Command::OpenBatch:
        if (state.worker.valid() || state.opening || state.cancelling) break;
        if (request.directory.empty()) throw std::invalid_argument("Choose a batch output directory to open.");
        state.pendingOpen = fs::absolute(request.directory).lexically_normal();
        break;
      case Command::Cancel:
        if (state.cancelling || !state.running()) break;
        if (state.worker.valid()) {
          state.jobStop.request_stop();
          state.cancelling = true;
        } else if (!state.opening && !state.pendingOpen) {
          state.cancelRemote = true;
          state.cancelling = true;
        }
        break;
      case Command::ReviewBatch:
        if (!state.job.ranges || state.output.empty()) break;
        state.openReview(state.output, true);
        gui.setDatasetReviewVisible(true);
        break;
      case Command::OpenRecording:
        if (request.directory.empty()) throw std::invalid_argument("Choose a recorded dataset folder.");
        state.openReview(fs::absolute(request.directory).lexically_normal(), false);
        break;
      case Command::SelectFrame:
        if (request.ordinal >= state.frameCount || request.ordinal == state.selected) break;
        if (state.fromBatch) state.annotationsDirectory.clear();
        state.selectFrame(request.ordinal);
        break;
      case Command::SetChannel:
        if (state.frame && static_cast<std::size_t>(request.channel) < state.frame->images.size() &&
            !state.frame->images[static_cast<std::size_t>(request.channel)].empty()) state.channel = request.channel;
        break;
      case Command::LoadAnnotations:
        if (!state.frame || request.directory.empty()) throw std::invalid_argument("Open a recorded frame and choose its annotation export folder.");
        state.annotationsDirectory = fs::absolute(request.directory).lexically_normal();
        state.overlays.reset();
        state.annotationsStatus.clear();
        ++state.revision;
        break;
      case Command::ClearAnnotations:
        state.annotationsDirectory.clear();
        state.annotationsStatus.clear();
        state.overlays.reset();
        ++state.revision;
        break;
      }
    } catch (const std::exception& error) {
      if (command <= Command::Cancel) state.jobStatus = failureMessage(error);
      else if (command == Command::LoadAnnotations) state.annotationsStatus = failureMessage(error);
      else state.reviewStatus = failureMessage(error);
    }
  }

  if (!state.worker.valid() && !state.inspect.valid()) {
    try {
      if (std::exchange(state.cancelRemote, false)) state.inspectBatch(state.output, false, true);
      else if (state.pendingOpen) state.inspectBatch(std::move(*std::exchange(state.pendingOpen, std::nullopt)), true);
      else if (state.job.progress.phase == "running" && Clock::now() >= state.nextPoll) {
        state.nextPoll = Clock::now() + std::chrono::seconds(1);
        state.inspectBatch(state.output, false);
      }
    } catch (const std::exception& error) {
      state.jobStatus = failureMessage(error);
      state.cancelling = false;
    }
  }
  try { state.pollReview(); }
  catch (const std::exception& error) { state.reviewStatus = failureMessage(error); }

  const bool imageChanged = state.uploadedFrame.lock() != state.frame || state.channel != state.uploadedChannel;
  const bool maskChanged = state.uploadedOverlays.lock() != state.overlays;
  if ((state.image.descriptor != VK_NULL_HANDLE && (imageChanged || !state.frame)) ||
      (state.mask.descriptor != VK_NULL_HANDLE && (maskChanged || !state.overlays))) {
    subs_.frameSyncManager->waitForAllFrames();
    if (imageChanged || !state.frame) state.image.retire();
    if (maskChanged || !state.overlays) state.mask.retire();
  }
  if (state.frame && gui.datasetReviewVisible()) {
    const auto format = svc_.swapChainManager.needsShaderSrgbEncoding() ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
    if (state.image.descriptor == VK_NULL_HANDLE && imageChanged) {
      state.uploadedFrame = state.frame;
      state.uploadedChannel = state.channel;
      try {
        state.image.upload(svc_.allocationManager, state.frame->images[static_cast<std::size_t>(state.channel)],
                           state.frame->displayWidth, state.frame->displayHeight, format, "Recorded sensor frame");
      } catch (const std::exception& error) {
        state.reviewStatus = error.what();
      }
    }
    if (state.overlays && !state.overlays->maskRgba.empty() && state.mask.descriptor == VK_NULL_HANDLE && maskChanged) {
      state.uploadedOverlays = state.overlays;
      try {
        state.mask.upload(svc_.allocationManager, state.overlays->maskRgba, state.frame->displayWidth,
                          state.frame->displayHeight, format, "Recorded instance masks");
      } catch (const std::exception& error) {
        state.annotationsStatus = error.what();
      }
    }
  }

  const auto& authored = gui.datasetRecipeState();
  const auto& progress = state.job.progress;
  gui.setDatasetCaptureState({.savedRecipe = authored.draft && !authored.dirty ? authored.draft->path : fs::path{},
      .jobRecipe = state.recipe, .output = state.output, .logPath = progress.log,
      .jobPhase = progress.phase, .jobStatus = state.jobStatus.empty() ? progress.diagnostic : state.jobStatus,
      .currentSample = progress.current, .completed = progress.completed, .total = progress.total,
      .jobBusy = state.worker.valid() || state.opening || state.pendingOpen.has_value() || state.cancelling,
      .running = state.running(),
      .cancelling = state.cancelling || progress.cancelRequested, .canResume = state.canResume(),
      .reviewDirectory = state.reviewDirectory, .annotationsDirectory = state.annotationsDirectory,
      .reviewStatus = state.reviewStatus, .annotationsStatus = state.annotationsStatus,
      .reviewRanges = state.reviewRanges, .frameCount = state.frameCount, .selectedFrame = state.selected,
      .reviewBusy = state.reviewWorker.valid(), .reviewFromBatch = state.fromBatch, .channel = state.channel,
      .frame = state.frame, .overlays = state.overlays, .imageTextureId = reinterpret_cast<uint64_t>(state.image.descriptor),
      .maskTextureId = reinterpret_cast<uint64_t>(state.mask.descriptor)});
}

void RendererFrontend::appendDatasetReviewTelemetry(nlohmann::json& json) const {
  if (!datasetCapture_ || !subs_.guiManager || !subs_.guiManager->datasetReviewVisible()) return;
  const auto& state = *datasetCapture_;
  auto& report = json["datasetReview"];
  report = {{"directory", util::pathToUtf8(state.reviewDirectory)}, {"status", state.reviewStatus},
      {"annotationsDirectory", util::pathToUtf8(state.annotationsDirectory)}, {"annotationsStatus", state.annotationsStatus},
      {"frameCount", state.frameCount}, {"selectedFrame", state.selected},
      {"imageAvailable", state.image.descriptor != VK_NULL_HANDLE},
      {"maskAvailable", state.mask.descriptor != VK_NULL_HANDLE},
      {"annotationBoxes", state.overlays ? state.overlays->boxes.size() : 0}};
  if (state.frame)
    report["frame"] = {{"index", state.frame->frameIndex}, {"sourceKind", state.frame->sourceKind},
        {"resolution", {state.frame->width, state.frame->height}}};
}

void RendererFrontend::retireDatasetCaptureTextures() {
  if (!datasetCapture_) return;
  datasetCapture_->image.retire();
  datasetCapture_->mask.retire();
  datasetCapture_->uploadedFrame.reset();
  datasetCapture_->uploadedOverlays.reset();
}

void RendererFrontend::shutdownDatasetCapture() {
  if (datasetCapture_) datasetCapture_->jobStop.request_stop();
  retireDatasetCaptureTextures();
  datasetCapture_.reset();
}

} // namespace container::renderer
