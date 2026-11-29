#include "Container/utility/GuiManager.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>

namespace container::ui {
namespace {

std::string lowerAscii(std::string_view value) {
  std::string result(value);
  std::ranges::transform(result, result.begin(), [](unsigned char byte) {
    return static_cast<char>(byte < 128 ? std::tolower(byte) : byte);
  });
  return result;
}

GLFWwindow* mainWindow() {
  return static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
}

} // namespace

std::optional<std::string> GuiManager::chooseModelFile() {
  try {
    const auto path = PickNativeModelPath(mainWindow(), NativeModelPickerMode::OpenModel);
    if (path) return container::util::pathToUtf8(*path);
  } catch (const std::exception& error) {
    statusMessage_ = error.what();
  }
  return std::nullopt;
}

void GuiManager::chooseModelFolder() {
  modelFolderVisible_ = true;
  try {
    if (auto path = PickNativeModelPath(mainWindow(), NativeModelPickerMode::SelectFolder))
      requestModelFolderScan(std::move(*path));
  } catch (const std::exception& error) {
    modelFolderError_ = error.what();
  }
}

void GuiManager::requestModelFolderScan(std::filesystem::path folder) {
  modelFolderVisible_ = true;
  modelFolderInput_ = container::util::pathToUtf8(folder);
  modelFolderError_.clear();
  selectedFolderModel_ = std::numeric_limits<size_t>::max();
  modelFolderContents_ = {};
  filteredFolderModels_.clear();
  if (modelFolderScan_.valid()) {
    modelFolderScanStop_.request_stop();
    pendingModelFolder_ = std::move(folder);
    return;
  }
  modelFolder_ = std::move(folder);
  modelFolderScanStop_ = std::stop_source{};
  try {
    modelFolderScan_ = std::async(std::launch::async, [root = modelFolder_, stop = modelFolderScanStop_.get_token()] {
      const auto absoluteRoot = std::filesystem::absolute(root).lexically_normal();
      const auto indexed = IndexModelFolder(absoluteRoot, stop);
      FolderModels result{.skipped = indexed.skippedEntries, .truncated = indexed.truncated};
      result.files.reserve(indexed.files.size());
      for (const auto& path : indexed.files) {
        if (stop.stop_requested()) break;
        auto label = container::util::pathToUtf8(path.lexically_relative(absoluteRoot));
        if (label.empty()) label = container::util::pathToUtf8(path.filename());
        auto searchKey = lowerAscii(label);
        result.files.push_back({container::util::pathToUtf8(path), std::move(label), std::move(searchKey)});
      }
      return result;
    });
  } catch (const std::exception& error) {
    modelFolderError_ = error.what();
  }
}

void GuiManager::drawModelFolderBrowser(std::string_view activeModelPath) {
  if (modelFolderScan_.valid() && modelFolderScan_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    try {
      auto results = modelFolderScan_.get();
      if (!pendingModelFolder_) {
        modelFolderContents_ = std::move(results);
        folderFilterDirty_ = true;
      }
    } catch (const std::exception& error) {
      if (!pendingModelFolder_) modelFolderError_ = error.what();
    }
    if (auto pending = std::exchange(pendingModelFolder_, std::nullopt))
      requestModelFolderScan(std::move(*pending));
  }
  if (!modelFolderVisible_) return;

  ImGui::SetNextWindowSize(ImVec2(440, 480), ImGuiCond_FirstUseEver);
  if (ImGui::Begin("Folder Assets", &modelFolderVisible_)) {
    if (ImGui::Button("Choose folder…")) chooseModelFolder();
    ImGui::SameLine();
    const float scanWidth = ImGui::CalcTextSize("Scan").x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - scanWidth - ImGui::GetStyle().ItemSpacing.x));
    const bool scanEntered = ImGui::InputTextWithHint("##folder-path", "Folder path", &modelFolderInput_, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const bool scanClicked = ImGui::Button("Scan");
    if ((scanEntered || scanClicked) && !modelFolderInput_.empty())
      requestModelFolderScan(container::util::pathFromUtf8(modelFolderInput_));

    if (!modelFolderError_.empty()) ImGui::TextWrapped("%s", modelFolderError_.c_str());
    if (modelFolderScan_.valid()) {
      ImGui::TextDisabled("Scanning subfolders…");
    } else if (!modelFolder_.empty() && modelFolderError_.empty()) {
      ImGui::TextDisabled("%zu models found", modelFolderContents_.files.size());
      if (modelFolderContents_.skipped) ImGui::TextDisabled("%zu entries skipped", modelFolderContents_.skipped);
      if (modelFolderContents_.truncated) ImGui::TextWrapped("Scan limit reached. Choose a smaller folder to see more results.");
    }

    ImGui::SetNextItemWidth(-1.0f);
    const bool filterChanged = ImGui::InputTextWithHint("##folder-filter", "Filter by name or subfolder", &modelFolderFilter_);
    if (std::exchange(folderFilterDirty_, false) || filterChanged) {
      filteredFolderModels_.clear();
      const auto filter = lowerAscii(modelFolderFilter_);
      for (size_t index = 0; index < modelFolderContents_.files.size(); ++index) {
        if (modelFolderContents_.files[index].searchKey.find(filter) != std::string::npos)
          filteredFolderModels_.push_back(index);
      }
      if (std::ranges::find(filteredFolderModels_, selectedFolderModel_) == filteredFolderModels_.end())
        selectedFolderModel_ = std::numeric_limits<size_t>::max();
    }

    bool open = false;
    const float actionsHeight = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
    if (ImGui::BeginChild("##folder-models", ImVec2(0, -actionsHeight), ImGuiChildFlags_Borders)) {
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(filteredFolderModels_.size()));
      while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
          const size_t model = filteredFolderModels_[index];
          const auto& row = modelFolderContents_.files[model];
          ImGui::PushID(index);
          if (ImGui::Selectable(row.label.c_str(), selectedFolderModel_ == model, ImGuiSelectableFlags_AllowDoubleClick)) {
            selectedFolderModel_ = model;
            open = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
          }
          if (ImGui::BeginItemTooltip()) {
            ImGui::TextUnformatted(row.path.c_str());
            ImGui::EndTooltip();
          }
          ImGui::PopID();
        }
      }
    }
    ImGui::EndChild();

    const bool hasSelection = selectedFolderModel_ < modelFolderContents_.files.size();
    ImGui::BeginDisabled(!hasSelection);
    open |= ImGui::Button("Open model");
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool canMerge = hasSelection && isGltfMergePath(activeModelPath) &&
        isGltfMergePath(modelFolderContents_.files[selectedFolderModel_].path);
    ImGui::BeginDisabled(!canMerge);
    const bool merge = ImGui::Button("Merge glTF");
    ImGui::EndDisabled();
    if (!canMerge && ImGui::BeginItemTooltip()) {
      ImGui::TextUnformatted("Open a glTF scene and select a glTF or GLB file to merge.");
      ImGui::EndTooltip();
    }
    try {
      if (hasSelection && open) {
        const auto& file = modelFolderContents_.files[selectedFolderModel_];
        modelPathInput_ = file.path;
        selectedSampleModelIndex_ = sampleModelIndexForPath(file.path);
        queueModelLoadRequest(file.path, importScale_, file.label);
        statusMessage_ = "Model load requested: " + file.label;
        modelFolderError_.clear();
      } else if (canMerge && merge) {
        const auto& file = modelFolderContents_.files[selectedFolderModel_];
        queueModelMergeRequest(file.path, container::util::pathToUtf8(container::util::pathFromUtf8(file.path).stem()));
        statusMessage_ = "Model merge requested: " + file.label;
        modelFolderError_.clear();
      }
    } catch (const std::exception& error) {
      modelFolderError_ = error.what();
    }
  }
  ImGui::End();
}

} // namespace container::ui
