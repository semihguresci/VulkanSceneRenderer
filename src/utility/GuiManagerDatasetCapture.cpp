#include "Container/utility/GuiManager.h"

#include "Container/utility/DatasetCaptureOverlays.h"
#include "Container/utility/DatasetCaptureReview.h"
#include "Container/utility/DatasetCaptureUi.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <exception>
#include <optional>
#include <string_view>
#include <utility>

namespace container::ui {

struct DatasetCapturePanelState {
  std::filesystem::path observedRecipe, observedOutput, observedRecording, observedAnnotations, observedReview;
  std::string recipe, output, recording, annotations;
  std::string jobPickerError, reviewPickerError;
  uint32_t frameNumber{1}, observedFrame{};
  bool showMasks{true}, showBoxes{true};
  std::optional<std::array<uint32_t, 2>> probe;
};

namespace {

using Request = DatasetCaptureRequest;
using Command = Request::Command;
using Channel = dataset::CaptureReviewChannel;
using Frame = dataset::CaptureReviewFrame;
using Pixel = std::array<uint32_t, 2>;
namespace fs = std::filesystem;

constexpr std::array kChannels{
    std::pair{Channel::Rgb, "RGB"}, std::pair{Channel::Depth, "Depth"},
    std::pair{Channel::ClassId, "Class ID"}, std::pair{Channel::InstanceId, "Instance ID"},
    std::pair{Channel::Normals, "Normals"}};

void sameLineIfFits(const char* label) {
  const auto& style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
}

void fieldWidth(const char* label, float maxCharacters) {
  const float available = ImGui::GetContentRegionAvail().x;
  const float labelWidth = ImGui::CalcTextSize(label).x + ImGui::GetStyle().ItemInnerSpacing.x;
  ImGui::SetNextItemWidth(std::max(1.0f, std::min(available - labelWidth, maxCharacters * ImGui::GetFontSize())));
}

void panelWindow(float width, float height, bool focus) {
  const auto* controls = ImGui::FindWindowByName("Scene Controls");
  const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
  const ImGuiID dock = controls ? controls->DockId : settings ? settings->DockId : 0;
  if (dock && ImGui::DockBuilderGetNode(dock)) ImGui::SetNextWindowDockID(dock, ImGuiCond_FirstUseEver);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto work = ImGui::GetMainViewport()->WorkSize;
  ImGui::SetNextWindowSize({std::min(width * dpi, work.x), std::min(height * dpi, work.y)}, ImGuiCond_FirstUseEver);
  if (focus) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
}

bool navFocus(const char* label) {
  const auto& context = *ImGui::GetCurrentContext();
  return context.NavWindow == ImGui::GetCurrentWindow() && context.NavId == ImGui::GetID(label);
}

bool actionButton(const char* label, bool enabled) {
  ImGui::BeginDisabled(!enabled);
  const bool pressed = ImGui::Button(label);
  ImGui::EndDisabled();
  return pressed;
}

bool pathField(const char* label, const char* id, std::string& value, std::string& error, bool focus = false) {
  ImGui::TextUnformatted(label);
  if (focus) ImGui::SetKeyboardFocusHere();
  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool submitted = ImGui::InputText(id, &value, ImGuiInputTextFlags_EnterReturnsTrue);
  if (ImGui::IsItemEdited()) error.clear();
  return submitted;
}

void syncPath(std::string& input, fs::path& observed, const fs::path& actual) {
  if (observed == actual) return;
  if (input.empty() || input == util::pathToUtf8(observed)) input = util::pathToUtf8(actual);
  observed = actual;
}

template<class Action>
void reportPathError(std::string& message, Action action) {
  try {
    action();
    message.clear();
  } catch (const std::exception& error) {
    message = error.what();
  }
}

void inlineError(const std::string& message) {
  if (message.empty()) return;
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, .60f, .54f, 1.0f));
  ImGui::TextWrapped("%s", message.c_str());
  ImGui::PopStyleColor();
}

GLFWwindow* nativeOwner() {
  return static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
}

const char* jobPhaseLabel(std::string_view phase) {
  if (phase == "starting") return "Preparing capture";
  if (phase == "running") return "Capturing";
  if (phase == "cancelled") return "Cancelled";
  if (phase == "interrupted") return "Interrupted";
  if (phase == "failed") return "Failed";
  if (phase == "complete") return "Complete";
  if (phase == "ready") return "Ready";
  return "Capture status";
}

void drawJobStatus(const DatasetCaptureState& state) {
  if (state.output.empty() && state.jobStatus.empty()) return;
  ImGui::SeparatorText(state.cancelling ? "Stopping after the active sample" : jobPhaseLabel(state.jobPhase));
  if (state.total) {
    const auto text = std::to_string(state.completed) + " / " + std::to_string(state.total) + " samples";
    const auto fraction = std::min(1.0f, static_cast<float>(state.completed) / static_cast<float>(state.total));
    ImGui::ProgressBar(fraction, {-FLT_MIN, 0.0f}, text.c_str());
  }
  if (!state.currentSample.empty()) ImGui::TextWrapped("Current sample  %s", state.currentSample.c_str());
  if (!state.output.empty()) {
    ImGui::TextDisabled("Output");
    ImGui::TextWrapped("%s", util::pathToUtf8(state.output).c_str());
  }
  if (state.jobPhase == "failed") inlineError(state.jobStatus);
  else if (!state.jobStatus.empty()) ImGui::TextWrapped("%s", state.jobStatus.c_str());
  if (!state.logPath.empty()) {
    ImGui::TextDisabled("Sample log");
    ImGui::TextWrapped("%s", util::pathToUtf8(state.logPath).c_str());
  }
}

void drawJobs(const DatasetCaptureState& state, DatasetCapturePanelState& panel, std::vector<Request>& requests,
              bool& reviewVisible, bool& reviewFocus) {
  syncPath(panel.recipe, panel.observedRecipe, state.jobRecipe);
  syncPath(panel.output, panel.observedOutput, state.output);
  const auto submit = [&](Command command) {
    reportPathError(panel.jobPickerError, [&] {
      Request request{.command = command, .directory = util::pathFromUtf8(panel.output)};
      if (command == Command::Start || command == Command::Resume) request.recipe = util::pathFromUtf8(panel.recipe);
      requests.push_back(std::move(request));
    });
  };

  const bool canBrowseBatch = !state.jobBusy;
  const bool canOpen = canBrowseBatch && !panel.output.empty();
  const bool canStart = canOpen && !state.running && !panel.recipe.empty();
  const bool canResume = canStart && state.canResume;
  const bool canCancel = state.running && !state.cancelling;
  const bool canReview = state.completed != 0 && !state.output.empty();
  const bool canUseSaved = !state.savedRecipe.empty();
  const bool focusCancel = canCancel && ((!canStart && navFocus("Start")) || (!canResume && navFocus("Resume")));
  const bool focusRecipe = !focusCancel && ((!canStart && navFocus("Start")) || (!canResume && navFocus("Resume")) ||
      (!canOpen && navFocus("Open batch")) || (!canCancel && navFocus("Cancel")) ||
      (!canReview && navFocus("Review frames")) || (!canUseSaved && navFocus("Use saved recipe")) ||
      (!canBrowseBatch && navFocus("Browse batch…")));

  pathField("Recipe file", "##CaptureRecipePath", panel.recipe, panel.jobPickerError, focusRecipe);
  if (ImGui::Button("Browse recipe…")) reportPathError(panel.jobPickerError, [&] {
    if (const auto path = PickNativeDatasetRecipePath(nativeOwner(), NativeDatasetRecipePickerMode::Open))
      panel.recipe = util::pathToUtf8(*path);
  });
  sameLineIfFits("Use saved recipe");
  if (actionButton("Use saved recipe", canUseSaved)) {
    panel.recipe = util::pathToUtf8(state.savedRecipe);
    panel.jobPickerError.clear();
  }

  pathField("Output directory", "##CaptureOutputPath", panel.output, panel.jobPickerError);
  if (ImGui::Button("Choose parent…")) reportPathError(panel.jobPickerError, [&] {
    if (const auto path = PickNativeModelPath(nativeOwner(), NativeModelPickerMode::SelectFolder)) {
      auto leaf = util::pathFromUtf8(panel.output).lexically_normal().filename();
      if (leaf.empty() || leaf == "." || leaf == "..") leaf = "capture-output";
      panel.output = util::pathToUtf8(*path / leaf);
    }
  });
  sameLineIfFits("Browse batch…");
  if (actionButton("Browse batch…", canBrowseBatch)) reportPathError(panel.jobPickerError, [&] {
    if (const auto path = PickNativeModelPath(nativeOwner(), NativeModelPickerMode::SelectFolder)) {
      panel.output = util::pathToUtf8(*path);
      requests.push_back({.command = Command::OpenBatch, .directory = *path});
    }
  });

  if (actionButton("Start", canStart)) submit(Command::Start);
  sameLineIfFits("Open batch");
  if (actionButton("Open batch", canOpen)) submit(Command::OpenBatch);
  sameLineIfFits("Resume");
  if (actionButton("Resume", canResume)) submit(Command::Resume);
  sameLineIfFits("Cancel");
  if (focusCancel) ImGui::SetKeyboardFocusHere();
  if (actionButton("Cancel", canCancel)) requests.push_back({.command = Command::Cancel});
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && state.running)
    ImGui::SetTooltip("The active sample finishes before the job stops.");
  sameLineIfFits("Review frames");
  if (actionButton("Review frames", canReview)) {
    requests.push_back({.command = Command::ReviewBatch});
    reviewVisible = reviewFocus = true;
  }
  inlineError(panel.jobPickerError);
  drawJobStatus(state);
}

void drawFrameNavigation(const DatasetCaptureState& state, DatasetCapturePanelState& panel,
                         std::vector<Request>& requests) {
  if (!state.frameCount) return;
  if (panel.observedFrame != state.selectedFrame || panel.observedReview != state.reviewDirectory) {
    panel.observedFrame = state.selectedFrame;
    panel.observedReview = state.reviewDirectory;
    panel.frameNumber = state.selectedFrame + 1U;
  }
  const auto chooseFrame = [&](uint32_t ordinal) {
    if (ordinal != state.selectedFrame) requests.push_back({.command = Command::SelectFrame, .ordinal = ordinal});
  };
  const bool canPrev = state.selectedFrame > 0;
  const bool canNext = state.selectedFrame < state.frameCount - 1U;
  const bool focusFrame = (!canPrev && navFocus("Previous")) || (!canNext && navFocus("Next"));
  if (actionButton("Previous", canPrev)) chooseFrame(state.selectedFrame - 1U);
  sameLineIfFits("Next");
  if (actionButton("Next", canNext)) chooseFrame(state.selectedFrame + 1U);
  const float available = ImGui::GetContentRegionAvail().x;
  if (available > 18.0f * ImGui::GetFontSize()) ImGui::SameLine();
  if (focusFrame) ImGui::SetKeyboardFocusHere();
  fieldWidth("Frame", 6.0f);
  if (ImGui::InputScalar("Frame", ImGuiDataType_U32, &panel.frameNumber, nullptr, nullptr, "%u",
                        ImGuiInputTextFlags_EnterReturnsTrue)) {
    panel.frameNumber = std::clamp(panel.frameNumber, 1U, state.frameCount);
    chooseFrame(panel.frameNumber - 1U);
  }
  const auto count = "/ " + std::to_string(state.frameCount);
  sameLineIfFits(count.c_str());
  ImGui::TextDisabled("%s", count.c_str());
}

void drawFrameList(const DatasetCaptureState& state, std::vector<Request>& requests) {
  if (!state.frameCount || !ImGui::TreeNode("Frame list")) return;
  const float height = std::min(state.frameCount, 5U) * ImGui::GetTextLineHeightWithSpacing() +
      2.0f * ImGui::GetStyle().FramePadding.y;
  if (ImGui::BeginChild("##RecordedFrames", {0.0f, height}, ImGuiChildFlags_Borders)) {
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(state.frameCount));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto ordinal = static_cast<uint32_t>(i);
        const auto sample = state.reviewRanges ? captureSampleId(*state.reviewRanges, ordinal) : std::string{};
        const auto label = sample.empty() ? std::to_string(ordinal + 1U) : std::to_string(ordinal + 1U) + "  " + sample;
        const bool current = ordinal == state.selectedFrame;
        if (ImGui::Selectable(label.c_str(), current) && !current)
          requests.push_back({.command = Command::SelectFrame, .ordinal = ordinal});
      }
    }
  }
  ImGui::EndChild();
  ImGui::TreePop();
}

struct ImageRect {
  ImVec2 min, max;
  uint32_t width, height;

  [[nodiscard]] ImVec2 edge(double x, double y) const {
    return {min.x + static_cast<float>((x / width) * (max.x - min.x)),
            min.y + static_cast<float>((y / height) * (max.y - min.y))};
  }

  [[nodiscard]] std::optional<Pixel> hit(ImVec2 point) const {
    if (point.x < min.x || point.y < min.y || point.x >= max.x || point.y >= max.y) return std::nullopt;
    return Pixel{std::min(width - 1U, static_cast<uint32_t>(double(point.x - min.x) * width / (max.x - min.x))),
                 std::min(height - 1U, static_cast<uint32_t>(double(point.y - min.y) * height / (max.y - min.y)))};
  }
};

void probeValue(const Frame& frame, Pixel pixel) {
  const auto index = static_cast<std::size_t>(pixel[1]) * frame.width + pixel[0];
  const auto instanceId = frame.instanceIds[index];
  const auto classId = frame.classIds[index];
  const auto depth = frame.depth[index];
  if (instanceId) {
    const auto it = frame.classNames.find(classId);
    if (it != frame.classNames.end()) ImGui::TextWrapped("Class  %s (%u)", it->second.c_str(), classId);
    else ImGui::Text("Class ID  %u", classId);
    ImGui::Text("Instance ID  %u", instanceId);
  } else if (depth > 0.0f || frame.missingDepth[index]) {
    ImGui::TextUnformatted("Unlabelled surface");
  } else {
    ImGui::TextUnformatted("Background");
  }
  if (depth > 0.0f) ImGui::Text("Axial depth  %.6g m", static_cast<double>(depth));
  else ImGui::TextDisabled("%s", frame.missingDepth[index] ? "Invalid depth" : "Depth unavailable");
}

void drawCanvas(const DatasetCaptureState& state, DatasetCapturePanelState& panel) {
  if (!state.frame || !state.imageTextureId) return;
  const auto& frame = *state.frame;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const float scale = std::min(ImGui::GetContentRegionAvail().x / static_cast<float>(frame.width),
                               320.0f * dpi / static_cast<float>(frame.height));
  if (scale <= 0.0f) return;
  const ImVec2 size{frame.width * scale, frame.height * scale};
  ImGui::InvisibleButton("Probe image pixel", size);
  if (!ImGui::IsItemVisible()) return;
  const ImageRect rect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), frame.width, frame.height};
  auto* draw = ImGui::GetWindowDrawList();
  draw->PushClipRect(rect.min, rect.max, true);
  draw->AddImage(static_cast<ImTextureID>(state.imageTextureId), rect.min, rect.max);
  if (panel.showMasks && state.maskTextureId)
    draw->AddImage(static_cast<ImTextureID>(state.maskTextureId), rect.min, rect.max);
  if (panel.showBoxes && state.overlays) {
    for (const auto& box : state.overlays->boxes) {
      const auto topLeft = rect.edge(box.x, box.y);
      const auto bottomRight = rect.edge(box.x + box.width, box.y + box.height);
      if (!ImGui::IsRectVisible(topLeft, bottomRight)) continue;
      draw->AddRect(topLeft, bottomRight, IM_COL32(10, 23, 30, 230), 0.0f, 0, 3.0f * dpi);
      draw->AddRect(topLeft, bottomRight, IM_COL32(121, 232, 223, 255), 0.0f, 0, dpi);
    }
  }
  if (ImGui::IsItemHovered()) {
    if (const auto pixel = rect.hit(ImGui::GetIO().MousePos)) {
      if (ImGui::IsItemClicked()) panel.probe = pixel;
      if (ImGui::BeginTooltip()) {
        ImGui::Text("%s  [%u, %u]", frame.sampleId.c_str(), (*pixel)[0], (*pixel)[1]);
        probeValue(frame, *pixel);
        ImGui::EndTooltip();
      }
    }
  }
  if (panel.probe) {
    const auto center = rect.edge((*panel.probe)[0] + .5, (*panel.probe)[1] + .5);
    draw->AddCircle(center, 5.0f * dpi, IM_COL32(15, 23, 32, 255), 0, 3.0f * dpi);
    draw->AddCircle(center, 5.0f * dpi, IM_COL32(255, 232, 146, 255), 0, dpi);
  }
  draw->PopClipRect();
}

void drawPixelProbe(const Frame& frame, DatasetCapturePanelState& panel) {
  ImGui::SeparatorText("Pixel probe");
  Pixel coordinate = panel.probe.value_or(Pixel{});
  constexpr uint32_t step = 1U;
  fieldWidth("X (px)", 7.0f);
  const bool xEdited = ImGui::InputScalar("X (px)", ImGuiDataType_U32, &coordinate[0], &step);
  if (ImGui::GetContentRegionAvail().x > 19.0f * ImGui::GetFontSize()) ImGui::SameLine();
  fieldWidth("Y (px)", 7.0f);
  const bool yEdited = ImGui::InputScalar("Y (px)", ImGuiDataType_U32, &coordinate[1], &step);
  if (xEdited || yEdited) {
    coordinate[0] = std::min(coordinate[0], frame.width - 1U);
    coordinate[1] = std::min(coordinate[1], frame.height - 1U);
    panel.probe = coordinate;
  }
  if (panel.probe) probeValue(frame, *panel.probe);
  else ImGui::TextDisabled("Click the image or enter a pixel coordinate.");
}

void drawReview(const DatasetCaptureState& state, DatasetCapturePanelState& panel, std::vector<Request>& requests) {
  if (!state.reviewFromBatch) syncPath(panel.recording, panel.observedRecording, state.reviewDirectory);
  syncPath(panel.annotations, panel.observedAnnotations, state.annotationsDirectory);
  const auto submit = [&](Command command, const std::string& path) {
    reportPathError(panel.reviewPickerError, [&] {
      requests.push_back({.command = command, .directory = util::pathFromUtf8(path)});
    });
  };
  const auto pick = [&](Command command, std::string& field) {
    reportPathError(panel.reviewPickerError, [&] {
      if (const auto path = PickNativeModelPath(nativeOwner(), NativeModelPickerMode::SelectFolder)) {
        field = util::pathToUtf8(*path);
        requests.push_back({.command = command, .directory = *path});
      }
    });
  };

  const bool canOpenRecording = !panel.recording.empty();
  const bool canBrowseAnnotations = static_cast<bool>(state.frame);
  const bool canOpenAnnotations = canBrowseAnnotations && !panel.annotations.empty();
  const bool canClearAnnotations = !state.annotationsDirectory.empty();
  const bool focusRecording = (!canOpenRecording && navFocus("Open recording")) ||
      (!state.frame && (navFocus("Channel") || navFocus("X (px)") || navFocus("Y (px)"))) ||
      (!state.frameCount && (navFocus("Previous") || navFocus("Next") || navFocus("Frame")));
  const bool enterRecording = pathField("Recorded dataset folder", "##RecordingPath", panel.recording,
                                         panel.reviewPickerError, focusRecording);
  if (actionButton("Open recording", canOpenRecording) || (enterRecording && canOpenRecording))
    submit(Command::OpenRecording, panel.recording);
  sameLineIfFits("Browse recording…");
  if (ImGui::Button("Browse recording…")) pick(Command::OpenRecording, panel.recording);

  if (state.reviewFromBatch && !state.reviewDirectory.empty()) {
    ImGui::TextDisabled("Capture batch");
    ImGui::TextWrapped("%s", util::pathToUtf8(state.reviewDirectory).c_str());
  }
  const bool focusAnnotations = (!canOpenAnnotations && navFocus("Load export")) ||
      (!canBrowseAnnotations && navFocus("Browse export…")) ||
      (!canClearAnnotations && navFocus("Clear export")) ||
      (!state.overlays && (navFocus("Masks") || navFocus("Boxes")));
  const bool enterAnnotations = pathField("Annotation export folder", "##AnnotationPath", panel.annotations,
                                           panel.reviewPickerError, focusAnnotations);
  if (actionButton("Load export", canOpenAnnotations) || (enterAnnotations && canOpenAnnotations))
    submit(Command::LoadAnnotations, panel.annotations);
  sameLineIfFits("Browse export…");
  if (actionButton("Browse export…", canBrowseAnnotations)) pick(Command::LoadAnnotations, panel.annotations);
  sameLineIfFits("Clear export");
  if (actionButton("Clear export", canClearAnnotations)) {
    panel.annotations.clear();
    panel.reviewPickerError.clear();
    requests.push_back({.command = Command::ClearAnnotations});
  }
  inlineError(panel.reviewPickerError);
  if (!state.reviewStatus.empty()) ImGui::TextWrapped("%s", state.reviewStatus.c_str());
  if (!state.annotationsStatus.empty()) ImGui::TextWrapped("%s", state.annotationsStatus.c_str());
  drawFrameNavigation(state, panel, requests);

  if (!state.frame) {
    if (state.reviewBusy) ImGui::TextDisabled("Reading recorded frame…");
    drawFrameList(state, requests);
    return;
  }
  const auto& frame = *state.frame;
  if (panel.probe && ((*panel.probe)[0] >= frame.width || (*panel.probe)[1] >= frame.height)) panel.probe.reset();
  ImGui::TextWrapped("%s  ·  %u × %u", frame.sampleId.c_str(), frame.width, frame.height);
  if (!frame.split.empty()) ImGui::TextDisabled("Dataset split  %s", frame.split.c_str());
  const char* channelLabel = kChannels[static_cast<std::size_t>(state.channel)].second;
  fieldWidth("Channel", 9.0f);
  if (ImGui::BeginCombo("Channel", channelLabel)) {
    for (const auto& [channel, label] : kChannels) {
      const bool current = channel == state.channel;
      const bool missing = channel == Channel::Normals && frame.images[static_cast<std::size_t>(channel)].empty();
      if (ImGui::Selectable(label, current, missing ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None))
        requests.push_back({.command = Command::SetChannel, .channel = channel});
      if (current) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  if (state.channel == Channel::Depth)
    ImGui::TextDisabled("Axial metres  ·  %.4g to %.4g m", frame.nearMeters, frame.farMeters);
  if (state.overlays) {
    ImGui::Checkbox("Masks", &panel.showMasks);
    sameLineIfFits("Boxes");
    ImGui::Checkbox("Boxes", &panel.showBoxes);
    if (state.overlays->boxes.empty()) ImGui::TextDisabled("No visible exported instances");
  }
  drawCanvas(state, panel);
  drawPixelProbe(frame, panel);
  drawFrameList(state, requests);
}

} // namespace

void GuiManager::drawDatasetCapturePanels() {
  if (!initialized_ || !imguiFrameOpen_ || (!captureJobsVisible_ && !datasetReviewVisible_)) return;
  if (!datasetCapturePanel_) datasetCapturePanel_ = std::make_shared<DatasetCapturePanelState>();
  auto& panel = *datasetCapturePanel_;
  if (captureJobsVisible_) {
    panelWindow(460.0f, 550.0f, std::exchange(captureJobsFocus_, false));
    if (ImGui::Begin(kCaptureJobsWindow, &captureJobsVisible_))
      drawJobs(datasetCaptureState_, panel, datasetCaptureRequests_, datasetReviewVisible_, datasetReviewFocus_);
    ImGui::End();
  }
  if (datasetReviewVisible_) {
    panelWindow(510.0f, 730.0f, datasetReviewFocus_);
    if (ImGui::Begin(kDatasetReviewWindow, &datasetReviewVisible_)) {
      // Selecting a docked tab can take a frame. Consume focus once its content is visible.
      datasetReviewFocus_ = false;
      drawReview(datasetCaptureState_, panel, datasetCaptureRequests_);
    }
    ImGui::End();
  }
}

} // namespace container::ui
