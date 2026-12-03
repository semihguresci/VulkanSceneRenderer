#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/scene/CameraController.h"
#include "Container/robotics/CameraPlacement.h"
#include "Container/robotics/GltfSensorLabels.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/DatasetRecipeDocument.h"
#include "Container/utility/EditHistory.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/TextureImageData.h"

#include <glm/gtc/quaternion.hpp>
#include <imgui_impl_vulkan.h>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <stdexcept>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Draft = std::shared_ptr<const dataset::RecipeDraft>;
using Command = ui::DatasetRecipeRequest::Command;

struct PreviewImage {
  dataset::RecipePreview capture;
  material::TextureImageData pixels;
};

struct RecipeJob {
  Draft document;
  std::optional<PreviewImage> image;
};

template<class T>
bool ready(std::future<T>& future) {
  return future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

Json fixedAxes(const glm::dvec3 value) {
  return Json::array({{value.x, value.x}, {value.y, value.y}, {value.z, value.z}});
}

Json recipeCamera(const robotics::CameraPlacementCandidate& candidate) {
  const auto& c = candidate.settings;
  const auto baseFromCamera = glm::mat4_cast(c.baseFromCamera.rotation);
  const auto worldFromBase = candidate.frame.worldFromCamera * glm::transpose(baseFromCamera);
  const auto rpy = glm::eulerAngles(glm::normalize(glm::quat_cast(glm::dmat3(worldFromBase))));
  return {{"intrinsics", {{"width", c.width}, {"height", c.height}, {"fx", c.fx}, {"fy", c.fy},
                          {"cx", c.cx}, {"cy", c.cy}, {"nearMeters", c.nearMeters}, {"farMeters", c.farMeters}}},
          {"worldFromBase", {{"xyz", fixedAxes(glm::dvec3(worldFromBase[3]))},
                             {"rpy", fixedAxes(rpy)}}}};
}

Json defaultRecipeCamera() {
  const robotics::SensorCameraSettings c{};
  return {{"intrinsics", {{"width", c.width}, {"height", c.height}, {"fx", c.fx}, {"fy", c.fy},
                          {"cx", c.cx}, {"cy", c.cy}, {"nearMeters", c.nearMeters}, {"farMeters", c.farMeters}}},
          {"worldFromBase", {{"xyz", fixedAxes({-3.0, 0.0, 1.0})}, {"rpy", fixedAxes({0, 0, 0})}}}};
}

// The capture worker already verified the published EXR. Preview only its
// three scene-linear colour channels and keep the editor upload bounded.
material::TextureImageData decodePreview(const fs::path& path) {
  constexpr auto maxBytes = 384ull * 1024 * 1024;
  const auto size = fs::file_size(path);
  if (!size || size > maxBytes) throw std::invalid_argument("Preview EXR exceeds its size limit");
  std::vector<unsigned char> bytes(static_cast<size_t>(size));
  std::ifstream input(path, std::ios::binary);
  if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)) ||
      input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("Cannot read the preview EXR");

  struct Exr {
    EXRHeader header;
    EXRImage image;
    Exr() { InitEXRHeader(&header); InitEXRImage(&image); }
    ~Exr() { FreeEXRImage(&image); FreeEXRHeader(&header); }
  } exr;
  EXRVersion version{};
  const char* error = nullptr;
  if (ParseEXRVersionFromMemory(&version, bytes.data(), bytes.size()) != TINYEXR_SUCCESS ||
      version.multipart || version.non_image || version.tiled)
    throw std::runtime_error("Preview requires a scanline EXR");
  if (ParseEXRHeaderFromMemory(&exr.header, &version, bytes.data(), bytes.size(), &error) != TINYEXR_SUCCESS) {
    if (error) FreeEXRErrorMessage(error);
    throw std::runtime_error("Cannot read the preview EXR header");
  }
  const auto& window = exr.header.data_window;
  const auto width = int64_t(window.max_x) - window.min_x + 1;
  const auto height = int64_t(window.max_y) - window.min_y + 1;
  if (width <= 0 || height <= 0 || width > 8192 || height > 8192 || width * height > 8'388'608 ||
      exr.header.num_channels > 16)
    throw std::invalid_argument("Preview EXR dimensions or channel count exceed the sensor limits");

  constexpr std::array names{"R", "G", "B"};
  std::array<int, 3> planes{-1, -1, -1};
  for (int i = 0; i < exr.header.num_channels; ++i) {
    for (size_t channel = 0; channel < names.size(); ++channel) {
      if (std::string_view(exr.header.channels[i].name) == names[channel] &&
          exr.header.pixel_types[i] == TINYEXR_PIXELTYPE_FLOAT)
        planes[channel] = i;
    }
  }
  if (std::ranges::any_of(planes, [](int plane) { return plane < 0; }))
    throw std::runtime_error("Preview EXR is missing Float32 RGB channels");
  if (LoadEXRImageFromMemory(&exr.image, &exr.header, bytes.data(), bytes.size(), &error) != TINYEXR_SUCCESS) {
    if (error) FreeEXRErrorMessage(error);
    throw std::runtime_error("Cannot decode the preview EXR image");
  }
  if (!exr.image.images || exr.image.width != width || exr.image.height != height)
    throw std::runtime_error("Preview EXR plane layout does not match the capture");

  const auto scale = std::min(1.0, 1024.0 / double(std::max(width, height)));
  const auto previewWidth = static_cast<uint32_t>(std::max(1.0, std::round(width * scale)));
  const auto previewHeight = static_cast<uint32_t>(std::max(1.0, std::round(height * scale)));
  material::TextureMipLevel mip{previewWidth, previewHeight, std::vector<std::byte>(size_t(previewWidth) * previewHeight * 4)};
  const auto encode = [](float linear) {
    const auto value = std::clamp(std::isfinite(linear) ? linear : 0.0f, 0.0f, 1.0f);
    const auto encoded = value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
    return std::byte(static_cast<uint8_t>(std::lround(255 * encoded)));
  };
  for (uint32_t y = 0; y < previewHeight; ++y) {
    const auto row = int64_t(y) * height / previewHeight;
    for (uint32_t x = 0; x < previewWidth; ++x) {
      const auto source = row * width + int64_t(x) * width / previewWidth;
      const auto target = (size_t(y) * previewWidth + x) * 4;
      for (size_t channel = 0; channel < names.size(); ++channel)
        mip.bytes[target + channel] = encode(reinterpret_cast<const float*>(exr.image.images[planes[channel]])[source]);
      mip.bytes[target + 3] = std::byte{255};
    }
  }
  return {.format = VK_FORMAT_R8G8B8A8_SRGB, .mips = {std::move(mip)}};
}

fs::path captureRenderer() {
#ifdef _WIN32
  return util::executableDirectory() / "VulkanSceneRenderer.exe";
#else
  return util::executableDirectory() / "VulkanSceneRenderer";
#endif
}

} // namespace

struct RendererFrontend::DatasetRecipeSession {
  Draft draft, saved, validating, validated, sourceCheckedDraft;
  util::EditHistory history{32};
  Command pending{};
  std::future<RecipeJob> job;
  std::future<std::string> validation;
  std::string status, fieldError;
  std::optional<dataset::RecipePreview> preview;
  material::TextureImageData previewPixels;
  using Lease = gpu::AllocationManager::TextureAllocationLease;
  std::shared_ptr<const Lease> previewLease;
  VkDescriptorSet previewDescriptor{VK_NULL_HANDLE};
  fs::path sourceCheckedAsset;
  std::optional<uint32_t> activeSource;
  const geometry::GltfSourceInventory* sourceCheckedInventory{};
  uint64_t sourceCheckedGraph{};
  size_t sourceCheckedScene{};
  float sourceCheckedScale{};

  [[nodiscard]] bool dirty() const { return draft && draft != saved; }
};

void RendererFrontend::processDatasetRecipe() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  auto request = gui.consumeDatasetRecipeRequest();
  if (!datasetRecipe_ && !request && !gui.datasetRecipeVisible()) return;
  if (!datasetRecipe_) datasetRecipe_ = std::make_shared<DatasetRecipeSession>();
  auto& state = *datasetRecipe_;

  auto clearPreview = [&] {
    if (state.previewDescriptor != VK_NULL_HANDLE) subs_.frameSyncManager->waitForAllFrames();
    retireDatasetRecipePreview();
    state.preview.reset();
    state.previewPixels = {};
  };
  auto edit = [&](Draft after, const char* label) {
    const auto before = state.draft;
    if (!before || !after || *before == *after) return;
    if (before->path != after->path) throw std::invalid_argument("Use Save As to change the recipe path");
    auto apply = [&state](Draft draft) { state.draft = std::move(draft); return true; };
    state.history.execute({label, [apply, before] { return apply(before); }, [apply, after] { return apply(after); }});
    clearPreview();
    state.status.clear();
  };

  try {
    if (ready(state.validation)) {
      const auto error = state.validation.get();
      state.validated = std::exchange(state.validating, {});
      if (state.validated == state.draft) state.fieldError = error;
    }
    if (ready(state.job)) {
      auto result = state.job.get();
      clearPreview();
      if (result.image) {
        state.preview.emplace(std::move(result.image->capture));
        state.previewPixels = std::move(result.image->pixels);
        state.status = "Rendered " + state.preview->sampleId;
      } else {
        const auto old = state.draft;
        state.draft = std::move(result.document);
        if (state.pending != Command::Save || (old && old->path != state.draft->path)) state.history.clear();
        state.saved = state.pending == Command::Create ? Draft{} : state.draft;
        state.status = state.pending == Command::Save ? "Recipe saved" :
                       state.pending == Command::Open ? "Recipe opened" : "Recipe started from the active assembly";
      }
    }
    if (request && !state.job.valid()) {
      const auto path = request->path;
      const auto kind = request->command;
      if ((kind == Command::Create || kind == Command::Open) && state.dirty() && !request->discardChanges)
        throw std::invalid_argument("Save the current recipe or confirm discarding its edits first");
      if ((kind == Command::Save || kind == Command::Preview || kind == Command::UseViewportCamera) && request->draft)
        edit(request->draft, "Edit dataset recipe");
      const auto draft = state.draft;
      switch (kind) {
      case Command::Create: {
        const auto* scene = subs_.sceneManager.get();
        const auto* inventory = scene ? scene->projectSourceInventory() : nullptr;
        if (!inventory || scene->loadedPrimarySourcePath().empty() || modelLoadPending())
          throw std::invalid_argument("Open a glTF or GLB assembly in the viewport first");
        const robotics::GltfSensorLabelMap source{.source = *inventory, .metersPerSourceUnit = scene->importScale(),
                                                .sceneIndex = static_cast<uint32_t>(scene->selectedScene())};
        Json label{{"schema", "container.gltf-sensor-labels"}, {"version", 1}, {"backgroundId", 0},
                   {"source", robotics::gltfSensorLabelSourceJson(source)},
                   {"classes", Json::array()}, {"instances", Json::array()}};
        // The default lens is editable even if the active view is orthographic.
        auto camera = defaultRecipeCamera();
        const auto* authored = renderCameraOverride();
        if (authored ? !authored->orthographic : subs_.cameraController && !subs_.cameraController->isOrthographic()) {
          const auto extent = svc_.swapChainManager.extent();
          const auto height = std::clamp<uint32_t>(extent.height, 1, 720);
          const auto width = std::clamp(uint32_t(std::lround(double(extent.width) * height /
                                       std::max(1u, extent.height))), 1u, 1280u);
          camera = recipeCamera(viewportCameraPlacement({width, height}, 1.0));
        }
        const auto asset = scene->loadedPrimarySourcePath();
        state.pending = kind;
        state.job = std::async(std::launch::async, [asset, label = std::move(label), camera = std::move(camera)] {
          return RecipeJob{std::make_shared<const dataset::RecipeDraft>(dataset::createRecipeDraft(asset, label, camera))};
        });
        state.status = "Reading assembly";
        break;
      }
      case Command::Open:
        if (path.empty()) throw std::invalid_argument("Choose a recipe file to open");
        state.pending = kind;
        state.job = std::async(std::launch::async, [path] {
          return RecipeJob{std::make_shared<const dataset::RecipeDraft>(dataset::loadRecipeDraft(path))};
        });
        state.status = "Opening recipe";
        break;
      case Command::Save:
        if (!draft) throw std::invalid_argument("Create or open a recipe first");
        state.pending = kind;
        state.job = std::async(std::launch::async, [draft, path] {
          return RecipeJob{std::make_shared<const dataset::RecipeDraft>(dataset::saveRecipeDraft(*draft,
              path.empty() ? draft->path : path))};
        });
        state.status = "Saving recipe";
        break;
      case Command::Preview:
        if (!draft) throw std::invalid_argument("Create or open a recipe first");
        state.pending = kind;
        state.job = std::async(std::launch::async, [draft, ordinal = request->ordinal,
            renderer = captureRenderer(), validation = svc_.config.enableValidationLayers] {
          auto capture = dataset::previewRecipeDraft(*draft, renderer, ordinal, validation);
          auto pixels = decodePreview(capture.exr);
          return RecipeJob{.image = PreviewImage{std::move(capture), std::move(pixels)}};
        });
        state.status = "Rendering the selected sample";
        break;
      case Command::Edit:
        edit(request->draft, "Edit dataset recipe");
        break;
      case Command::UseViewportCamera: {
        if (!draft) throw std::invalid_argument("Create or open a recipe first");
        auto after = std::make_shared<dataset::RecipeDraft>(*draft);
        auto& camera = after->recipe.at("camera");
        const auto& lens = camera.at("intrinsics");
        const auto width = lens.at("width").get<uint32_t>(), height = lens.at("height").get<uint32_t>();
        if (!width || !height || width > 8192 || height > 8192 || uint64_t(width) * height > 8'388'608)
          throw std::invalid_argument("camera.intrinsics: enter a valid output width and height");
        const auto chosen = recipeCamera(viewportCameraPlacement({width, height}, 1.0));
        camera["intrinsics"] = chosen["intrinsics"];
        camera["worldFromBase"] = chosen["worldFromBase"];
        edit(std::move(after), "Use viewport camera");
        break;
      }
      case Command::Undo:
      case Command::Redo:
        if (kind == Command::Undo ? state.history.undo() : state.history.redo()) {
          clearPreview();
          state.status = kind == Command::Undo ? "Undid recipe edit" : "Redid recipe edit";
        }
        break;
      }
    }
    if (state.draft && state.draft != state.validated && !state.validation.valid() && !state.job.valid()) {
      state.validating = state.draft;
      state.fieldError.clear();
      state.validation = std::async(std::launch::async, [draft = state.validating] {
        return dataset::validateRecipeDraft(*draft);
      });
    }
  } catch (const std::exception& error) {
    state.status = error.what();
  }
  if (state.preview && state.previewDescriptor == VK_NULL_HANDLE) {
    try {
      state.previewPixels.format = svc_.swapChainManager.needsShaderSrgbEncoding()
          ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
      auto batch = svc_.allocationManager.beginTextureAllocationBatch();
      const auto texture = svc_.allocationManager.createTextureFromImageData("Dataset recipe preview", state.previewPixels);
      auto lease = batch.commit();
      const auto descriptor = ImGui_ImplVulkan_AddTexture(texture.imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      if (descriptor == VK_NULL_HANDLE) throw std::runtime_error("Cannot allocate the preview texture");
      state.previewLease = std::move(lease);
      state.previewDescriptor = descriptor;
    } catch (const std::exception& error) {
      clearPreview();
      state.status = error.what();
    }
  }
  publishDatasetRecipeState();
}

void RendererFrontend::publishDatasetRecipeState() {
  auto& state = *datasetRecipe_;
  const auto* scene = subs_.sceneManager.get();
  const auto* inventory = scene ? scene->projectSourceInventory() : nullptr;
  const auto asset = inventory ? scene->loadedPrimarySourcePath() : fs::path{};
  const auto* authored = renderCameraOverride();
  ui::DatasetRecipeState view{.draft = state.draft, .sceneName = util::pathToUtf8(asset.filename()),
      .status = state.status, .fieldError = state.draft == state.validated ? state.fieldError : std::string{},
      .previewSampleId = state.preview ? state.preview->sampleId : std::string{},
      .canCreate = !asset.empty() && !modelLoadPending(),
      .canUseViewportCamera = authored ? !authored->orthographic :
          subs_.cameraController && !subs_.cameraController->isOrthographic(),
      .canUndo = state.history.canUndo(), .canRedo = state.history.canRedo(),
      .busy = state.job.valid(), .dirty = state.dirty()};

  if (inventory && state.draft) {
    if (state.sourceCheckedDraft != state.draft || state.sourceCheckedAsset != asset ||
        state.sourceCheckedInventory != inventory || state.sourceCheckedGraph != sceneGraph_.identity() ||
        state.sourceCheckedScene != scene->selectedScene() ||
        state.sourceCheckedScale != scene->importScale()) {
      state.sourceCheckedDraft = state.draft;
      state.sourceCheckedAsset = asset;
      state.sourceCheckedInventory = inventory;
      state.sourceCheckedGraph = sceneGraph_.identity();
      state.sourceCheckedScene = scene->selectedScene();
      state.sourceCheckedScale = scene->importScale();
      state.activeSource.reset();
      const auto& sources = state.draft->recipe.at("sources");
      for (size_t i = 0; i < sources.size(); ++i) {
        const auto& source = sources[i];
        if (source.at("sceneIndex") != scene->selectedScene() ||
            source.at("metersPerSourceUnit").get<float>() != scene->importScale()) continue;
        std::error_code error;
        const auto path = state.draft->path.parent_path() / util::pathFromUtf8(source.at("asset").get<std::string>());
        if (!fs::equivalent(path, asset, error)) continue;
        const robotics::GltfSensorLabelMap binding{.source = *inventory, .metersPerSourceUnit = scene->importScale(),
                                                  .sceneIndex = static_cast<uint32_t>(scene->selectedScene())};
        if (state.draft->labels.at(i).at("source") == robotics::gltfSensorLabelSourceJson(binding)) {
          state.activeSource = static_cast<uint32_t>(i);
          break;
        }
      }
    }
    view.activeSourceIndex = state.activeSource;
    const auto* selected = sceneGraph_.getNode(sceneState_.selectedMeshNode);
    if (view.activeSourceIndex && selected && !selected->retired && sceneGraph_.isNodeActive(sceneState_.selectedMeshNode)) {
      const auto* owner = selected->sourceNodeIndex >= 0 ? selected : sceneGraph_.getNode(selected->meshOwnerGraphNode);
      if (owner && owner->sourceNodeIndex >= 0) {
        const auto index = static_cast<size_t>(owner->sourceNodeIndex);
        const auto& source = scene->animationSource();
        if (index < source.nodes.size() && source.nodes[index].mesh >= 0 &&
            (selected->sourceInstanceIndex >= 0 || !source.nodes[index].extensions.contains("EXT_mesh_gpu_instancing"))) {
          view.selectedNode = static_cast<uint32_t>(index);
          if (selected->sourceInstanceIndex >= 0) view.selectedInstance = static_cast<uint32_t>(selected->sourceInstanceIndex);
        }
      }
    }
  }
  if (state.previewDescriptor != VK_NULL_HANDLE) {
    view.previewTextureId = reinterpret_cast<uint64_t>(state.previewDescriptor);
    view.previewWidth = state.previewPixels.mips.front().width;
    view.previewHeight = state.previewPixels.mips.front().height;
  }
  subs_.guiManager->setDatasetRecipeState(std::move(view));
}

void RendererFrontend::retireDatasetRecipePreview() {
  if (!datasetRecipe_) return;
  auto& state = *datasetRecipe_;
  if (state.previewDescriptor != VK_NULL_HANDLE) ImGui_ImplVulkan_RemoveTexture(state.previewDescriptor);
  state.previewDescriptor = VK_NULL_HANDLE;
  state.previewLease.reset();
}

void RendererFrontend::shutdownDatasetRecipe() {
  retireDatasetRecipePreview();
  datasetRecipe_.reset();
}

} // namespace container::renderer
