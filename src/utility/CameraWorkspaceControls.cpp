#include "Container/utility/CameraWorkspaceControls.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <exception>
#include <format>
#include <numbers>
#include <string_view>
#include <utility>

namespace container::ui {
namespace {

using Action = CameraWorkspaceAction;
using Source = CameraWorkspaceSource;

std::optional<std::int64_t> signedText(std::string_view input) {
  if (input.starts_with('+')) {
    input.remove_prefix(1);
    if (input.starts_with('-')) return std::nullopt;
  }
  if (input.empty()) return std::nullopt;
  std::int64_t result{};
  const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), result);
  if (error != std::errc{} || end != input.data() + input.size()) return std::nullopt;
  return result;
}

std::string timeLabel(std::int64_t ns) {
  const auto magnitude = ns < 0 ? static_cast<std::uint64_t>(-(ns + 1)) + 1 : static_cast<std::uint64_t>(ns);
  const auto ms = magnitude / 1'000'000;
  return std::format("{}{:02}:{:02}:{:02}.{:03}  ·  {} ns", ns < 0 ? "-" : "",
      ms / 3'600'000, ms / 60'000 % 60, ms / 1'000 % 60, ms % 1'000, ns);
}

void labelTime(const char* label, std::int64_t timeNs) {
  const auto formatted = timeLabel(timeNs);
  ImGui::TextWrapped("%s  %s", label, formatted.c_str());
}

void sameLineIfFits(const char* label) {
  const auto& style = ImGui::GetStyle();
  const auto width = ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2;
  const auto right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
}

std::int64_t seekAtPercent(double percent, std::int64_t first, std::int64_t last) {
  // The scrubber is approximate. The adjacent text field accepts exact signed nanoseconds.
  const auto start = static_cast<std::uint64_t>(first);
  const auto span = static_cast<std::uint64_t>(last) - start;
  const auto offset = std::round(static_cast<long double>(span) * percent / 100);
  if (offset <= 0) return first;
  if (offset >= static_cast<long double>(span)) return last;
  return static_cast<std::int64_t>(start + static_cast<std::uint64_t>(offset));
}

double percentAtTime(std::int64_t time, std::int64_t first, std::int64_t last) {
  if (first >= last) return 0.0;
  const auto start = static_cast<std::uint64_t>(first);
  const auto span = static_cast<std::uint64_t>(last) - start;
  const auto offset = static_cast<std::uint64_t>(std::clamp(time, first, last)) - start;
  return static_cast<double>(100 * static_cast<long double>(offset) / span);
}

std::optional<double> speedControl(const char* label, double speed) {
  constexpr double options[]{0.25, 0.5, 1.0, 1.5, 2.0, 4.0};
  const auto preview = std::format("{:g}×", speed);
  std::optional<double> selected;
  ImGui::TextUnformatted(label);
  const auto id = std::string("##") + label;
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo(id.c_str(), preview.c_str())) {
    for (const double option : options) {
      const auto name = std::format("{:g}×", option);
      if (ImGui::Selectable(name.c_str(), speed == option)) selected = option;
      if (speed == option) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }
  return selected;
}

std::optional<std::size_t> sourceChooser(const char* label, const char* addLabel,
    const std::vector<CameraWorkspaceSourceOption>& options, std::optional<std::size_t>& selected) {
  auto selectedOption = selected ? std::ranges::find(options, *selected, &CameraWorkspaceSourceOption::index)
                                 : options.end();
  if (selectedOption == options.end() || selectedOption->added) {
    selectedOption = std::ranges::find(options, false, &CameraWorkspaceSourceOption::added);
    selected = selectedOption == options.end() ? std::nullopt : std::optional{selectedOption->index};
  }
  const char* preview = selectedOption != options.end() ? selectedOption->label.c_str() :
      (options.empty() ? "No sources configured" : "All sources added");
  ImGui::TextUnformatted(label);
  const auto id = std::string("##") + label;
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo(id.c_str(), preview)) {
    for (const auto& option : options) {
      const auto optionId = std::to_string(option.index);
      ImGui::PushID(optionId.c_str());
      ImGui::BeginDisabled(option.added);
      if (ImGui::Selectable(option.label.c_str(), selected == option.index)) selected = option.index;
      if (selected == option.index) ImGui::SetItemDefaultFocus();
      ImGui::EndDisabled();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  ImGui::BeginDisabled(!selected);
  const bool add = ImGui::Button(addLabel);
  ImGui::EndDisabled();
  return add ? selected : std::nullopt;
}

const char* sourceName(Source source) {
  switch (source) {
    case Source::Live: return "Live camera";
    case Source::File: return "Video file";
    case Source::Archive: return "Session recording";
  }
  return "";
}

bool drawFrame(const CameraWorkspaceTileView& tile, bool enlarged) {
  if (!tile.textureId || !tile.width || !tile.height) return false;
  const auto available = ImGui::GetContentRegionAvail();
  if (available.x <= 0.0f) return false;

  const auto degrees = std::isfinite(tile.rotationDegrees) ? tile.rotationDegrees : 0.0;
  // Input angles are counterclockwise in a Y-up frame. ImGui Y points down.
  const auto radians = -std::remainder(degrees, 360.0) * std::numbers::pi / 180.0;
  const auto c = std::cos(radians);
  const auto s = std::sin(radians);
  const auto width = static_cast<double>(tile.width);
  const auto height = static_cast<double>(tile.height);
  const auto displayWidth = width * std::abs(c) + height * std::abs(s);
  const auto displayHeight = height * std::abs(c) + width * std::abs(s);
  const auto maxHeight = ImGui::GetFontSize() * (enlarged ? 32.0 : 14.0);
  const auto scale = std::min(available.x / displayWidth, maxHeight / displayHeight);
  const auto halfImageWidth = static_cast<float>(displayWidth * scale) * 0.5f;
  const auto imageHeight = static_cast<float>(displayHeight * scale);
  const auto origin = ImGui::GetCursorScreenPos();
  const ImVec2 center{origin.x + available.x * 0.5f, origin.y + imageHeight * 0.5f};
  const auto rotate = [&](double x, double y) {
    return ImVec2{center.x + static_cast<float>((x * c - y * s) * scale),
                  center.y + static_cast<float>((x * s + y * c) * scale)};
  };
  ImGui::Dummy({available.x, imageHeight});
  if (!ImGui::IsRectVisible({center.x - halfImageWidth, origin.y},
                            {center.x + halfImageWidth, origin.y + imageHeight})) return false;
  ImGui::GetWindowDrawList()->AddImageQuad(static_cast<ImTextureID>(tile.textureId),
      rotate(-width / 2, -height / 2), rotate(width / 2, -height / 2),
      rotate(width / 2, height / 2), rotate(-width / 2, height / 2));
  return true;
}

} // namespace

void CameraWorkspaceControls::openPath(const std::filesystem::path& path, CameraWorkspaceAction action) {
  if (path.empty()) return;
  auto& draft = action == Action::OpenFile ? recordingPath_ : sessionPath_;
  draft = util::pathToUtf8(path);
  pathError_.clear();
  requests_.push_back({.action = action, .path = path});
}

void CameraWorkspaceControls::drawSources(const CameraWorkspaceView& view) {
  ImGui::TextDisabled("Operator playback in editor UI captures");
  if (const auto index = sourceChooser("Live source", "Add live source", view.liveOptions, liveSource_))
    requests_.push_back({.action = Action::AddLive, .index = *index});
  if (!view.archiveOptions.empty() && !view.sessionLoading) {
    if (const auto index = sourceChooser("Session camera", "Add session camera", view.archiveOptions, archiveSource_))
      requests_.push_back({.action = Action::AddArchive, .index = *index});
  }

  auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
  try {
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool openRecording = ImGui::InputTextWithHint("##CameraRecordingPath", "Local recording path", &recordingPath_,
                                                        ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::Button("Open recording") || openRecording) openPath(util::pathFromUtf8(recordingPath_), Action::OpenFile);
    sameLineIfFits("Browse recording…");
    if (ImGui::Button("Browse recording…")) {
      if (const auto path = PickNativeVideoPath(owner)) openPath(*path, Action::OpenFile);
    }

    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool openSession = ImGui::InputTextWithHint("##CameraSessionPath", "Camera session directory", &sessionPath_,
                                                       ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::Button("Open session") || openSession) openPath(util::pathFromUtf8(sessionPath_), Action::OpenSession);
    sameLineIfFits("Browse session…");
    if (ImGui::Button("Browse session…")) {
      if (const auto path = PickNativeModelPath(owner, NativeModelPickerMode::SelectFolder))
        openPath(*path, Action::OpenSession);
    }
  } catch (const std::exception& error) {
    pathError_ = error.what();
  }
  if (!pathError_.empty()) ImGui::TextWrapped("%s", pathError_.c_str());
}

void CameraWorkspaceControls::drawGroup(const CameraWorkspaceView& view) {
  if (view.sessionLoading || !view.sessionAvailable) {
    groupSeekDraft_.reset();
    groupScrubbing_ = false;
    if (view.sessionLoading) ImGui::TextDisabled("Opening camera session");
    return;
  }
  if (!groupSeekDraft_) groupSeekDraft_.emplace(std::to_string(view.groupTimeNs));
  ImGui::SeparatorText("Session timeline");
  labelTime("Session time", view.groupTimeNs);
  if (ImGui::Button(view.groupPlaying ? "Pause session###CameraGroupPlay" : "Play session###CameraGroupPlay"))
    requests_.push_back({.action = Action::GroupToggle});

  if (view.groupStartNs < view.groupEndNs) {
    const double minimum = 0.0, maximum = 100.0;
    if (!groupScrubbing_) groupScrubPercent_ = percentAtTime(view.groupTimeNs, view.groupStartNs, view.groupEndNs);
    ImGui::TextUnformatted("Scrub session");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderScalar("##CameraGroupScrub", ImGuiDataType_Double, &groupScrubPercent_, &minimum, &maximum,
                        "%.0f%%", ImGuiSliderFlags_NoInput);
    groupScrubbing_ = ImGui::IsItemActive();
    const bool seekScrubTarget = ImGui::IsItemDeactivatedAfterEdit();
    if (groupScrubbing_)
      labelTime("Scrub target", seekAtPercent(groupScrubPercent_, view.groupStartNs, view.groupEndNs));
    if (seekScrubTarget) {
      const auto target = seekAtPercent(groupScrubPercent_, view.groupStartNs, view.groupEndNs);
      *groupSeekDraft_ = std::to_string(target);
      requests_.push_back({.action = Action::GroupSeek, .timeNs = target});
    }
  }

  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool seek = ImGui::InputTextWithHint("##CameraGroupTimeNs", "Session time in signed ns", &*groupSeekDraft_,
                                            ImGuiInputTextFlags_EnterReturnsTrue);
  const auto ns = signedText(*groupSeekDraft_);
  ImGui::BeginDisabled(!ns);
  if ((ImGui::Button("Seek session") || seek) && ns)
    requests_.push_back({.action = Action::GroupSeek, .timeNs = *ns});
  ImGui::EndDisabled();
  if (!ns && !groupSeekDraft_->empty()) ImGui::TextDisabled("Enter signed nanoseconds.");
  if (const auto speed = speedControl("Session speed", view.groupSpeed))
    requests_.push_back({.action = Action::GroupSpeed, .speed = *speed});
}

void CameraWorkspaceControls::drawTile(const CameraWorkspaceTileView& tile) {
  const auto id = std::to_string(tile.id);
  ImGui::PushID(id.c_str());
  const auto name = tile.robotId.empty() ? tile.cameraId : std::format("{} / {}", tile.robotId, tile.cameraId);
  ImGui::SeparatorText(name.c_str());
  if (drawFrame(tile, pinned_ == tile.id)) drawnTiles_.push_back(tile.id);
  if (ImGui::Button(pinned_ == tile.id ? "Unpin###CameraTilePin" : "Pin###CameraTilePin"))
    pinned_ = pinned_ == tile.id ? std::nullopt : std::optional{tile.id};
  sameLineIfFits("Remove");
  if (ImGui::Button("Remove")) {
    requests_.push_back({.action = Action::Remove, .tile = tile.id});
    if (pinned_ == tile.id) pinned_.reset();
    ImGui::PopID();
    return;
  }
  if (tile.canPlace) {
    sameLineIfFits("Place in scene");
    if (ImGui::Button("Place in scene"))
      requests_.push_back({.action = Action::PlaceInScene, .tile = tile.id});
  }
  if (tile.canRelink) {
    sameLineIfFits("Relink media");
    if (ImGui::Button("Relink media")) {
      relinkTile_ = tile.id;
      relinkSession_ = tile.source == Source::Archive;
      relinkPath_.clear();
      pathError_.clear();
      openRelink_ = true;
    }
  }
  ImGui::TextDisabled("%s%s", sourceName(tile.source), tile.sessionUnavailable ? " · Unsynchronized" : "");
  if (!tile.status.empty()) ImGui::TextWrapped("%s", tile.status.c_str());
  if (!tile.detail.empty()) ImGui::TextWrapped("%s", tile.detail.c_str());
  if (tile.ageMs && tile.skewMs) ImGui::TextWrapped("Age %.0f ms  ·  Skew %+.0f ms", *tile.ageMs, *tile.skewMs);
  else if (tile.ageMs) ImGui::TextWrapped("Age %.0f ms", *tile.ageMs);
  else if (tile.skewMs) ImGui::TextWrapped("Skew %+.0f ms", *tile.skewMs);
  if (tile.frameTimeNs) labelTime("Frame", *tile.frameTimeNs);
  if (tile.sessionTimeNs) labelTime("Session", *tile.sessionTimeNs);
  if (tile.requestedTimeNs && tile.requestedTimeNs != tile.frameTimeNs) labelTime("Requested", *tile.requestedTimeNs);
  if (!tile.streamDetails.empty() && ImGui::CollapsingHeader("Stream details"))
    ImGui::TextWrapped("%s", tile.streamDetails.c_str());
  if (tile.sessionEligible || tile.followsSession) {
    bool follow = tile.followsSession;
    if (ImGui::Checkbox("Follow session", &follow))
      requests_.push_back({.action = Action::FollowSession, .tile = tile.id, .enabled = follow});
    if (tile.source == Source::Live && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
      ImGui::SetTooltip("Keep using live frames and show their skew against the session clock.");
  }

  if (tile.source == Source::Live) {
    ImGui::BeginDisabled(!tile.hasLiveProfile);
    if (ImGui::Button(tile.liveHeld ? "Return to live###CameraTileHold" : "Hold###CameraTileHold")) {
      const auto action = tile.liveHeld ? Action::ReturnToLive : Action::HoldLive;
      requests_.push_back({.action = action, .tile = tile.id});
    }
    sameLineIfFits("Reconnect");
    if (ImGui::Button("Reconnect")) requests_.push_back({.action = Action::Reconnect, .tile = tile.id});
    ImGui::EndDisabled();
  } else {
    ImGui::BeginDisabled(!tile.canSeek || tile.followsSession);
    if (ImGui::Button(tile.playing ? "Pause###CameraTilePlay" : "Play###CameraTilePlay"))
      requests_.push_back({.action = Action::TogglePlay, .tile = tile.id});
    sameLineIfFits("Previous frame");
    if (ImGui::Button("Previous frame")) requests_.push_back({.action = Action::Previous, .tile = tile.id});
    sameLineIfFits("Next frame");
    if (ImGui::Button("Next frame")) requests_.push_back({.action = Action::Next, .tile = tile.id});
    auto& timeDraft = tileSeekDrafts_.try_emplace(tile.id, tile.frameTimeNs ? std::to_string(*tile.frameTimeNs)
                                                                          : std::string{}).first->second;
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool seek = ImGui::InputTextWithHint("##CameraTileTimeNs", "Frame time in signed ns", &timeDraft,
                                              ImGuiInputTextFlags_EnterReturnsTrue);
    const auto ns = signedText(timeDraft);
    ImGui::BeginDisabled(!ns);
    if ((ImGui::Button("Seek tile") || seek) && ns && tile.canSeek && !tile.followsSession)
      requests_.push_back({.action = Action::Seek, .tile = tile.id, .timeNs = *ns});
    ImGui::EndDisabled();
    if (!ns && !timeDraft.empty()) ImGui::TextDisabled("Enter signed nanoseconds.");
    if (const auto speed = speedControl("Playback speed", tile.speed))
      requests_.push_back({.action = Action::Speed, .tile = tile.id, .speed = *speed});
    ImGui::EndDisabled();
  }
  ImGui::PopID();
}

void CameraWorkspaceControls::restoreLayout(int columns, std::optional<std::uint64_t> pinned) {
  columns_ = std::clamp(columns, 1, 4);
  pinned_ = pinned;
  tileSeekDrafts_.clear();
  groupSeekDraft_.reset();
  groupScrubbing_ = false;
  relinkTile_.reset();
  openRelink_ = false;
}

void CameraWorkspaceControls::drawRelink() {
  if (openRelink_) {
    ImGui::OpenPopup("Relink recorded media");
    openRelink_ = false;
  }
  if (!ImGui::BeginPopupModal("Relink recorded media", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
  ImGui::TextUnformatted(relinkSession_ ? "Camera session directory" : "Video recording");
  ImGui::SetNextItemWidth(30.0f * ImGui::GetFontSize());
  const bool submit = ImGui::InputText("##CameraMediaRelinkPath", &relinkPath_, ImGuiInputTextFlags_EnterReturnsTrue);
  ImGui::SameLine();
  if (ImGui::Button("Browse…")) {
    auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
    auto path = relinkSession_ ? PickNativeModelPath(owner, NativeModelPickerMode::SelectFolder) : PickNativeVideoPath(owner);
    if (path) relinkPath_ = util::pathToUtf8(*path);
  }
  ImGui::BeginDisabled(relinkPath_.empty());
  const bool relink = ImGui::Button("Relink matching media");
  ImGui::EndDisabled();
  if ((relink || submit) && relinkTile_ && !relinkPath_.empty()) {
    try {
      requests_.push_back({.action = Action::RelinkMedia, .tile = *relinkTile_, .path = util::pathFromUtf8(relinkPath_)});
      pathError_.clear();
      ImGui::CloseCurrentPopup();
    } catch (const std::exception& error) {
      pathError_ = error.what();
    }
  }
  ImGui::SameLine();
  if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
  if (!pathError_.empty()) ImGui::TextWrapped("%s", pathError_.c_str());
  ImGui::EndPopup();
}

void CameraWorkspaceControls::draw(const CameraWorkspaceView& view, bool& open, bool requestFocus) {
  drawnTiles_.clear();
  if (!open) return;
  if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
      settings && settings->DockId && ImGui::DockBuilderGetNode(settings->DockId)) {
    ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
  }
  const auto dpi = ImGui::GetStyle().FontScaleDpi;
  const auto work = ImGui::GetMainViewport()->WorkSize;
  ImGui::SetNextWindowSize({std::min(800.f * dpi, work.x), std::min(730.f * dpi, work.y)}, ImGuiCond_FirstUseEver);
  if (requestFocus) ImGui::SetNextWindowFocus();
  if (ImGui::Begin(kCameraWorkspaceWindow, &open)) {
    const auto sourcesFlags = view.tiles.empty() ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
    if (ImGui::CollapsingHeader("Sources", sourcesFlags)) drawSources(view);
    if (!view.message.empty()) ImGui::TextWrapped("%s", view.message.c_str());
    drawGroup(view);
    int gridIndex = columns_ - 1;
    ImGui::TextUnformatted("Columns");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##CameraColumns", &gridIndex, "1\0" "2\0" "3\0" "4\0")) columns_ = gridIndex + 1;

    std::erase_if(tileSeekDrafts_, [&](const auto& draft) {
      return std::ranges::find(view.tiles, draft.first, &CameraWorkspaceTileView::id) == view.tiles.end();
    });
    const auto pinned = pinned_ ? std::ranges::find(view.tiles, *pinned_, &CameraWorkspaceTileView::id) : view.tiles.end();
    if (pinned == view.tiles.end()) pinned_.reset();
    if (pinned != view.tiles.end()) {
      drawTile(*pinned);
    } else if (!view.tiles.empty() &&
               ImGui::BeginTable("CameraWorkspaceGrid", columns_, ImGuiTableFlags_SizingStretchSame)) {
      for (const auto& tile : view.tiles) {
        ImGui::TableNextColumn();
        drawTile(tile);
      }
      ImGui::EndTable();
    }
    drawRelink();
  }
  ImGui::End();
}

std::vector<CameraWorkspaceRequest> CameraWorkspaceControls::consumeRequests() {
  return std::exchange(requests_, {});
}

} // namespace container::ui
