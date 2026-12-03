#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/temporal/TemporalManager.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/PhotoRegistrationDocument.h"
#include "Container/utility/PhotoRegistrationUi.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/TextureImageData.h"

#include <imgui_impl_vulkan.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <future>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Action = ui::PhotoRegistrationUiActionKind;
constexpr uint64_t kMaxPhotoFileBytes = 128ull * 1024 * 1024;
constexpr uint32_t kPhotoPreviewDimension = 2048;

struct LoadedPhoto {
  util::PhotoRegistrationAsset source;
  material::TextureImageData image;
  std::optional<util::PhotoRegistrationDocument> registration;
};

LoadedPhoto loadPhoto(fs::path path, bool registration) {
  std::optional<util::PhotoRegistrationDocument> document;
  if (registration) {
    document = util::LoadPhotoRegistrationDocument(path);
    util::ValidatePhotoRegistrationAssets(*document);
    path = document->photo.path;
  }
  path = fs::absolute(path).lexically_normal();
  const auto size = fs::file_size(path);
  if (!size || size > kMaxPhotoFileBytes)
    throw std::invalid_argument("Choose a nonempty PNG or JPEG up to 128 MiB.");
  std::vector<std::byte> bytes(static_cast<size_t>(size));
  std::ifstream input(path, std::ios::binary);
  if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
      input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("The photograph could not be read, or its size changed during import.");
  constexpr std::array<unsigned char, 8> png{137, 80, 78, 71, 13, 10, 26, 10};
  const auto data = std::span(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
  const bool jpeg = data.size() >= 3 && data[0] == 255 && data[1] == 216 && data[2] == 255;
  if (!jpeg && (data.size() < png.size() || !std::equal(png.begin(), png.end(), data.begin())))
    throw std::invalid_argument("The photograph must be a PNG or JPEG image.");
  const auto fingerprint = util::FingerprintContent(data);
  if (document && fingerprint != document->photo.fingerprint)
    throw std::runtime_error("The photograph changed during import.");
  auto decoded = material::DecodeTextureImage(bytes, {.isSrgb = true,
      .maxEncodedBytes = kMaxPhotoFileBytes, .maxDecodedBytes = 256ull * 1024 * 1024,
      .maxDimension = 8192, .maxMipLevels = 1, .allowedFormats = {VK_FORMAT_R8G8B8A8_SRGB}});
  return {{std::move(path), fingerprint}, std::move(decoded), std::move(document)};
}

bool needsRectification(const robotics::SensorCameraSettings& settings) {
  const auto& d = settings.distortion;
  return d && (d->k1 || d->k2 || d->k3 || d->p1 || d->p2);
}

material::TextureImageData photoPreview(const material::TextureImageData& source,
                                       const robotics::SensorCameraSettings* calibration = nullptr) {
  const auto& raw = source.mips.front();
  const auto maxLength = std::max(raw.width, raw.height);
  const double scale = std::min(1.0, double(kPhotoPreviewDimension) / maxLength);
  const auto width = static_cast<uint32_t>(std::max(1.0, std::round(raw.width * scale)));
  const auto height = static_cast<uint32_t>(std::max(1.0, std::round(raw.height * scale)));
  if (!calibration && width == raw.width && height == raw.height) return source;
  material::TextureMipLevel preview{width, height, std::vector<std::byte>(size_t(width) * height * 4)};
  const glm::dvec2 cell{double(raw.width) / width, double(raw.height) / height};
  for (uint32_t row = 0; row < height; ++row) {
    for (uint32_t col = 0; col < width; ++col) {
      const auto ideal = glm::dvec2(col + 0.5, row + 0.5) * cell;
      const auto pixel = calibration ? robotics::distortPhotoPixel(*calibration, ideal) : std::optional(ideal);
      if (!pixel || pixel->x < 0 || pixel->y < 0 || pixel->x >= raw.width || pixel->y >= raw.height)
        continue;
      const auto x = static_cast<uint32_t>(pixel->x);
      const auto y = static_cast<uint32_t>(pixel->y);
      const size_t src = (size_t(y) * raw.width + x) * 4;
      const size_t dst = (size_t(row) * width + col) * 4;
      std::copy_n(raw.bytes.data() + src, 4, preview.bytes.data() + dst);
    }
  }
  material::TextureImageData result{.format = source.format};
  result.mips.push_back(std::move(preview));
  return result;
}

struct PhotoTexture {
  std::shared_ptr<const gpu::AllocationManager::TextureAllocationLease> lease;
  VkDescriptorSet descriptor{VK_NULL_HANDLE};

  PhotoTexture() = default;
  PhotoTexture(std::shared_ptr<const gpu::AllocationManager::TextureAllocationLease> allocation, VkDescriptorSet set)
      : lease(std::move(allocation)), descriptor(set) {}
  PhotoTexture(PhotoTexture&& other) noexcept
      : lease(std::move(other.lease)), descriptor(std::exchange(other.descriptor, VK_NULL_HANDLE)) {}
  PhotoTexture& operator=(PhotoTexture&& other) noexcept {
    release();
    lease = std::move(other.lease);
    descriptor = std::exchange(other.descriptor, VK_NULL_HANDLE);
    return *this;
  }
  ~PhotoTexture() { release(); }

  void release() noexcept {
    if (descriptor != VK_NULL_HANDLE) ImGui_ImplVulkan_RemoveTexture(descriptor);
    descriptor = VK_NULL_HANDLE;
    lease.reset();
  }
};

PhotoTexture uploadPhoto(gpu::AllocationManager& allocator, material::TextureImageData image, VkFormat displayFormat) {
  image.format = displayFormat;
  auto batch = allocator.beginTextureAllocationBatch();
  const auto texture = allocator.createTextureFromImageData("Site photograph", image);
  auto lease = batch.commit();
  const auto descriptor = ImGui_ImplVulkan_AddTexture(texture.imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  if (descriptor == VK_NULL_HANDLE) throw std::runtime_error("Could not allocate the site photograph preview.");
  return {std::move(lease), descriptor};
}

using ModelStamp = std::tuple<const BimManager*, uint64_t, uint64_t, uint64_t>;

ModelStamp modelStamp(const BimManager* bim) {
  return bim ? ModelStamp(bim, bim->geometryRevision(), bim->metadataRevision(), bim->transformRevision())
             : ModelStamp{};
}

struct PickedLandmark {
  glm::dvec3 projectMetres;
  std::string label;
};

std::optional<PickedLandmark> landmark(const BimManager* manager, uint32_t object, glm::vec3 hit) {
  if (!manager || !manager->hasScene()) return std::nullopt;
  const auto metres = manager->modelMetersPerRendererUnit();
  const auto metadata = manager->metadataForObject(object);
  if (!metres || !std::isfinite(*metres) || *metres <= 0 || !metadata || metadata->guid.empty() ||
      !std::isfinite(hit.x) || !std::isfinite(hit.y) || !std::isfinite(hit.z)) return std::nullopt;
  std::string label(metadata->displayName.empty() ? metadata->type : metadata->displayName);
  if (!label.empty()) label += " · ";
  label += metadata->sourceId;
  label += " · ";
  label += metadata->guid;
  return PickedLandmark{glm::dvec3(hit) * *metres, std::move(label)};
}

std::pair<robotics::SensorCameraSettings, glm::vec4> photoViewportLens(
    const robotics::SensorCameraSettings& source, VkExtent2D extent) {
  const double photoAspect = double(source.width) / source.height;
  const double viewportAspect = double(extent.width) / extent.height;
  const double width = std::min(1.0, photoAspect / viewportAspect);
  const double height = std::min(1.0, viewportAspect / photoAspect);
  const double left = (1 - width) * .5;
  const double top = (1 - height) * .5;
  return {{.width = 1, .height = 1,
           .fx = source.fx / source.width * width, .fy = source.fy / source.height * height,
           .cx = left + source.cx / source.width * width, .cy = top + source.cy / source.height * height,
           .nearMeters = source.nearMeters, .farMeters = source.farMeters},
          {left, top, left + width, top + height}};
}

} // namespace

struct RendererFrontend::PhotoRegistrationState {
  std::optional<ui::PhotoRegistrationUiAction> queued;
  std::future<LoadedPhoto> loading;
  std::optional<LoadedPhoto> photo;
  PhotoTexture raw, rectified;
  VkFormat previewFormat{VK_FORMAT_UNDEFINED};
  std::optional<util::PhotoRegistrationAsset> model;
  ModelStamp stamp{};
  std::optional<robotics::SensorCameraSettings> calibration;
  std::vector<robotics::PhotoRegistrationPoint> points;
  std::vector<std::string> labels;
  std::optional<robotics::PhotoRegistrationFit> fit;
  double threshold{robotics::kPhotoRegistrationDefaultThresholdPixels};
  uint64_t imageGeneration{};
  VkExtent2D lastExtent{};
  glm::vec4 viewportPhotoRect{0, 0, 1, 1};
  std::string message;
  bool error{}, stale{};

  void status(std::string text, bool failed = false) {
    message = std::move(text);
    error = failed;
  }
};

void RendererFrontend::processPhotoRegistration() {
  if (!photoRegistration_) return;
  auto& state = *photoRegistration_;
  auto* bim = subs_.bimManager.get();
  const bool panelVisible = subs_.guiManager && subs_.guiManager->photoRegistrationVisible();
  const auto displayFormat = svc_.swapChainManager.needsShaderSrgbEncoding()
      ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
  const auto replaceRawPreview = [&](const material::TextureImageData& source) {
    auto replacement = uploadPhoto(svc_.allocationManager, photoPreview(source), displayFormat);
    if (state.raw.descriptor != VK_NULL_HANDLE || state.rectified.descriptor != VK_NULL_HANDLE)
      subs_.frameSyncManager->waitForAllFrames();
    retirePhotoRegistrationPreviews();
    state.raw = std::move(replacement);
    state.previewFormat = displayFormat;
  };
  const auto ensureRectifiedPreview = [&] {
    if (state.rectified.descriptor == VK_NULL_HANDLE && needsRectification(*state.calibration))
      state.rectified = uploadPhoto(svc_.allocationManager,
          photoPreview(state.photo->image, &*state.calibration), displayFormat);
  };
  const auto cancelPreview = [&] {
    if (photoRegistrationCamera_ && subs_.temporalManager)
      subs_.temporalManager->reset("site photograph comparison ended");
    photoRegistrationCamera_.reset();
  };
  const auto invalidateFit = [&] {
    cancelPreview();
    state.fit.reset();
    state.status({});
  };
  const auto bindModel = [&]() -> util::PhotoRegistrationAsset {
    if (!bim || !bim->hasScene() || !bim->modelMetersPerRendererUnit())
      throw std::runtime_error("Open a metric IFC model to pair photograph landmarks.");
    auto path = photoRegistrationModelPath();
    auto extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(), [](unsigned char ch) { return std::tolower(ch); });
    if (extension != ".ifc" && extension != ".vsrfederation")
      throw std::runtime_error("Open an IFC model or saved IFC workspace to pair photograph landmarks.");
    const auto fingerprint = util::FingerprintFileContent(path);
    if (extension == ".ifc") {
      const auto revisions = bim->modelSourceFingerprints();
      if (revisions.size() != 1 || revisions.front() != fingerprint)
        throw std::runtime_error("The IFC file changed. Reopen its verified revision before continuing.");
    }
    return {std::move(path), fingerprint};
  };
  const auto updatePreview = [&] {
    const auto extent = svc_.swapChainManager.extent();
    if (!extent.width || !extent.height)
      throw std::runtime_error("The viewport has no drawable area.");
    if (sensorCameraCapture_.camera || cameraPlacementViewActive())
      throw std::runtime_error("End the active sensor camera preview before comparing the photograph.");
    const double scale = *bim->modelMetersPerRendererUnit();
    auto pose = state.fit->projectFromCamera;
    pose[3] = glm::dvec4(glm::dvec3(pose[3]) / scale, 1);
    auto [lens, rectangle] = photoViewportLens(*state.calibration, extent);
    photoRegistrationCamera_ = calibratedRenderCamera(lens, pose, scale);
    state.viewportPhotoRect = rectangle;
    state.lastExtent = extent;
    if (subs_.temporalManager) subs_.temporalManager->reset("site photograph comparison camera changed");
  };

  if (state.model && !state.stale && modelStamp(bim) != state.stamp) {
    state.stale = true;
    invalidateFit();
    state.status("The IFC scene changed. Open the saved registration or begin a new photograph alignment.", true);
  }
  if (!panelVisible) cancelPreview();
  try {
    if (state.loading.valid() && state.loading.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      auto photo = state.loading.get();
      std::optional<util::PhotoRegistrationAsset> model;
      auto document = std::move(photo.registration);
      if (document) {
        model = bindModel();
        if (model->fingerprint != document->model.fingerprint)
          throw std::runtime_error("Open the IFC revision recorded with this photograph registration.");
        const auto& image = photo.image.mips.front();
        if (image.width != document->calibration.width || image.height != document->calibration.height)
          throw std::runtime_error("The calibrated image grid differs from the decoded photograph.");
      }
      replaceRawPreview(photo.image);
      invalidateFit();
      state.photo = std::move(photo);
      state.model = std::move(model);
      state.stamp = state.model ? modelStamp(bim) : ModelStamp{};
      state.calibration = document ? std::optional(document->calibration) : std::nullopt;
      state.points.clear();
      state.labels.clear();
      state.stale = false;
      if (document) {
        state.points = std::move(document->points);
        state.labels = std::move(document->landmarkIds);
        state.fit = std::move(document->fit);
        state.threshold = document->inlierThresholdPixels;
      } else {
        state.threshold = robotics::kPhotoRegistrationDefaultThresholdPixels;
      }
      ++state.imageGeneration;
      state.status(document ? "Opened the saved photograph registration." : "Photograph loaded. Enter its calibration.");
    }
    if (panelVisible && state.photo &&
        (state.raw.descriptor == VK_NULL_HANDLE || state.previewFormat != displayFormat))
      replaceRawPreview(state.photo->image);
    if (photoRegistrationCamera_) {
      if (sensorCameraCapture_.camera || cameraPlacementViewActive()) {
        cancelPreview();
      } else {
        ensureRectifiedPreview();
        const auto extent = svc_.swapChainManager.extent();
        if (extent.width && extent.height && (extent.width != state.lastExtent.width || extent.height != state.lastExtent.height))
          updatePreview();
      }
    }

    auto request = std::exchange(state.queued, std::nullopt);
    if (!request || state.loading.valid()) return;
    if (request->kind == Action::LoadPhoto || request->kind == Action::LoadRegistration) {
      auto path = util::pathFromUtf8(request->path);
      const bool registration = request->kind == Action::LoadRegistration;
      state.loading = std::async(std::launch::async, [path = std::move(path), registration] {
        return loadPhoto(path, registration);
      });
      state.status("Reading photograph and calibration evidence…");
      return;
    }
    if (!state.photo || state.stale) throw std::runtime_error("Open a photograph for the current IFC scene first.");
    const auto& image = state.photo->image.mips.front();
    switch (request->kind) {
    case Action::SetCalibration:
      robotics::validatePhotoRegistrationCalibration(request->calibration);
      if (request->calibration.width != image.width || request->calibration.height != image.height)
        throw std::invalid_argument("Calibration dimensions must match the photograph's recorded pixel grid.");
      if (!std::isfinite(request->calibration.nearMeters) || !std::isfinite(request->calibration.farMeters) ||
          request->calibration.nearMeters <= 0 || request->calibration.farMeters <= request->calibration.nearMeters)
        throw std::invalid_argument("Use positive, increasing near and far clip distances in metres.");
      invalidateFit();
      state.calibration = request->calibration;
      if (state.rectified.descriptor != VK_NULL_HANDLE) subs_.frameSyncManager->waitForAllFrames();
      state.rectified.release();
      break;
    case Action::AddPair: {
      if (!state.calibration || photoRegistrationCamera_ || !selectionNavigationAnchor_.valid ||
          selectionNavigationAnchor_.bimObject != selectedBimObjectIndex_)
        throw std::runtime_error("Pick a metric IFC landmark in the editor viewport first.");
      auto pick = landmark(bim, selectedBimObjectIndex_, selectionNavigationAnchor_.point);
      if (!pick) throw std::runtime_error("The selected point does not belong to an IFC occurrence.");
      const auto pixel = request->pixel;
      if (!std::isfinite(pixel.x) || !std::isfinite(pixel.y) || pixel.x < 0 || pixel.y < 0 ||
          pixel.x >= image.width || pixel.y >= image.height)
        throw std::invalid_argument("Choose a point inside the photograph.");
      if (state.points.size() >= robotics::kPhotoRegistrationMaxPoints)
        throw std::invalid_argument("Remove a landmark before adding another pair.");
      if (!state.model) {
        state.model = bindModel();
        state.stamp = modelStamp(bim);
      }
      state.points.reserve(state.points.size() + 1);
      state.labels.reserve(state.labels.size() + 1);
      state.points.push_back({pick->projectMetres, pixel, request->enabled});
      state.labels.push_back(std::move(pick->label));
      invalidateFit();
      break;
    }
    case Action::RemovePair:
    case Action::SetCheckOnly:
      if (request->pairIndex >= state.points.size())
        throw std::invalid_argument("The chosen landmark is no longer available.");
      if (request->kind == Action::RemovePair) {
        state.points.erase(state.points.begin() + request->pairIndex);
        state.labels.erase(state.labels.begin() + request->pairIndex);
      } else {
        state.points[request->pairIndex].checkOnly = request->enabled;
      }
      invalidateFit();
      break;
    case Action::Solve:
      if (!state.calibration || !state.model)
        throw std::runtime_error("Enter the calibration and pair IFC landmarks before solving.");
      state.fit = robotics::solvePhotoRegistration(*state.calibration, state.points, state.threshold);
      state.status("Pose solved. Review the residuals and compare the photograph in the viewport.");
      break;
    case Action::SetPreview:
      if (!request->enabled) {
        cancelPreview();
        break;
      }
      if (!state.fit || !state.calibration)
        throw std::runtime_error("Solve the camera pose before previewing it.");
      ensureRectifiedPreview();
      updatePreview();
      break;
    case Action::SaveRegistration: {
      if (!state.fit || !state.calibration || !state.model)
        throw std::runtime_error("Solve the camera pose before saving the registration.");
      auto currentModel = bindModel();
      if (currentModel.fingerprint != state.model->fingerprint)
        throw std::runtime_error("The IFC project changed after its landmarks were paired.");
      util::SavePhotoRegistrationDocument(util::pathFromUtf8(request->path),
          {state.photo->source, std::move(currentModel), *state.calibration,
           state.points, state.labels, *state.fit, state.threshold});
      state.status("Saved the photograph registration.");
      break;
    }
    case Action::LoadPhoto:
    case Action::LoadRegistration:
      break;
    }
  } catch (const std::exception& error) {
    state.status(error.what(), true);
  }
}

void RendererFrontend::drawPhotoRegistration(const ui::GuiPanelBounds& workArea, const ui::GuiPanelBounds& viewport) {
  if (!subs_.guiManager || !subs_.guiManager->photoRegistrationVisible()) return;
  if (!photoRegistration_) photoRegistration_ = std::make_shared<PhotoRegistrationState>();
  auto& state = *photoRegistration_;
  ui::PhotoRegistrationUiState panel;
  panel.imageGeneration = state.imageGeneration;
  panel.photoTextureId = reinterpret_cast<uintptr_t>(state.raw.descriptor);
  panel.previewTextureId = state.rectified.descriptor != VK_NULL_HANDLE
      ? reinterpret_cast<uintptr_t>(state.rectified.descriptor) : panel.photoTextureId;
  panel.status = state.message;
  panel.statusIsError = state.error;
  panel.busy = state.loading.valid() || state.queued.has_value();
  panel.calibration = state.stale ? std::nullopt : state.calibration;
  panel.hasPose = state.fit.has_value() && !state.stale;
  panel.preview = photoRegistrationCamera_.has_value();
  panel.viewportPhotoRect = state.viewportPhotoRect;
  if (state.photo) {
    const auto& image = state.photo->image.mips.front();
    panel.photoName = util::pathToUtf8(state.photo->source.path.filename());
    panel.width = image.width;
    panel.height = image.height;
  }
  if (selectionNavigationAnchor_.valid && selectionNavigationAnchor_.bimObject == selectedBimObjectIndex_) {
    if (const auto pick = landmark(subs_.bimManager.get(), selectedBimObjectIndex_, selectionNavigationAnchor_.point))
      panel.pickedLandmark = pick->label;
  }
  panel.canPair = panel.calibration && !panel.preview && !panel.pickedLandmark.empty();
  if (state.fit) {
    panel.inlierRmsPixels = state.fit->inlierRmsPixels;
    panel.checkRmsPixels = state.fit->checkRmsPixels;
    panel.inlierCount = state.fit->inlierCount;
  }
  panel.pairs.reserve(state.points.size());
  for (size_t index = 0; index < state.points.size(); ++index) {
    const auto& point = state.points[index];
    panel.pairs.push_back({point.imagePixel, state.labels[index], point.checkOnly,
        state.fit ? std::optional(state.fit->residuals[index]) : std::nullopt});
  }
  if (auto request = subs_.guiManager->drawPhotoRegistrationWindow(workArea, panel))
    state.queued = std::move(request);
  if (subs_.guiManager->photoRegistrationVisible())
    subs_.guiManager->drawPhotoRegistrationViewportOverlay(viewport, panel);
}

void RendererFrontend::retirePhotoRegistrationPreviews() {
  if (!photoRegistration_) return;
  photoRegistration_->rectified.release();
  photoRegistration_->raw.release();
  photoRegistration_->previewFormat = VK_FORMAT_UNDEFINED;
}

void RendererFrontend::shutdownPhotoRegistration() {
  photoRegistrationCamera_.reset();
  retirePhotoRegistrationPreviews();
  photoRegistration_.reset();
}

} // namespace container::renderer
