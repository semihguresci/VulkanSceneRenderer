#include "Container/utility/GuiManager.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace container::ui {
namespace {

using log::RendererDiagnosticsLogEntry;
using log::RendererDiagnosticsSeverity;

constexpr std::array kMinimumSeverity{
    RendererDiagnosticsSeverity::Info, RendererDiagnosticsSeverity::Warning,
    RendererDiagnosticsSeverity::Error, RendererDiagnosticsSeverity::Trace};

const char *SeverityLabel(RendererDiagnosticsSeverity severity) {
  switch (severity) {
    case RendererDiagnosticsSeverity::Trace: return "Trace";
    case RendererDiagnosticsSeverity::Debug: return "Debug";
    case RendererDiagnosticsSeverity::Info: return "Info";
    case RendererDiagnosticsSeverity::Warning: return "Warning";
    case RendererDiagnosticsSeverity::Error: return "Error";
    case RendererDiagnosticsSeverity::Critical: return "Critical";
  }
  return "Unknown";
}

bool MatchesLogText(std::string_view text, std::string_view query) {
  return query.empty() || std::ranges::search(text, query, [](unsigned char left, unsigned char right) {
    return std::tolower(left) == std::tolower(right);
  }).begin() != text.end();
}

std::string LogTimestamp(const RendererDiagnosticsLogEntry &entry) {
  const std::chrono::sys_time<std::chrono::milliseconds> time{
      std::chrono::milliseconds{entry.epochMilliseconds}};
  return std::format("{:%F %T} UTC", time);
}

std::string FormatLogEntry(const RendererDiagnosticsLogEntry &entry) {
  return std::format("{} [{}] [{}] {}", LogTimestamp(entry), SeverityLabel(entry.severity),
                     entry.source, entry.message);
}

}  // namespace

void GuiManager::drawRendererDiagnosticsLogs() {
  bool updated = false;
  if (auto snapshot = log::rendererDiagnosticsLogs(rendererDiagnosticsLogs_.sequence)) {
    rendererDiagnosticsLogs_ = std::move(*snapshot);
    updated = true;
  }

  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool searchChanged = ImGui::InputTextWithHint(
      "##LogSearch", "Search source or message", &rendererDiagnosticsLogSearch_);
  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool severityChanged = ImGui::Combo(
      "##LogSeverity", &rendererDiagnosticsLogSeverity_,
      "Info and above\0Warnings and errors\0Errors only\0All levels\0");
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Minimum log severity");

  const auto &entries = rendererDiagnosticsLogs_.entries;
  auto &matches = rendererDiagnosticsLogMatches_;
  if (updated || searchChanged || severityChanged) {
    matches.clear();
    for (size_t index = 0; index < entries.size(); ++index) {
      const auto &entry = entries[index];
      if (entry.severity >= kMinimumSeverity[rendererDiagnosticsLogSeverity_] &&
          (MatchesLogText(entry.source, rendererDiagnosticsLogSearch_) ||
           MatchesLogText(entry.message, rendererDiagnosticsLogSearch_))) {
        matches.push_back(index);
      }
    }
  }

  const float contentRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const bool followChanged = ImGui::Checkbox("Follow latest", &rendererDiagnosticsLogFollow_);
  constexpr auto copyLabel = "Copy filtered";
  const auto &style = ImGui::GetStyle();
  const float copyWidth = ImGui::CalcTextSize(copyLabel).x + style.FramePadding.x * 2.0f;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + copyWidth <= contentRight)
    ImGui::SameLine();
  ImGui::BeginDisabled(matches.empty());
  if (ImGui::Button(copyLabel)) {
    std::string report;
    for (const auto index : matches) {
      report += FormatLogEntry(entries[index]);
      report += '\n';
    }
    ImGui::SetClipboardText(report.c_str());
  }
  ImGui::EndDisabled();
  ImGui::TextDisabled("%zu of %zu recent messages", matches.size(), rendererDiagnosticsLogs_.entries.size());

  if (matches.empty()) {
    ImGui::TextWrapped("%s", rendererDiagnosticsLogs_.entries.empty()
                           ? "Waiting for renderer messages."
                           : "No messages match the current filters.");
    return;
  }

  constexpr auto flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
  const float height = std::max(ImGui::GetFrameHeightWithSpacing() * 5.0f,
                                ImGui::GetContentRegionAvail().y * 0.55f);
  if (ImGui::BeginTable("##RendererLogEntries", 2, flags, {0.0f, height})) {
    ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Warning").x);
    ImGui::TableSetupColumn("Message", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();

    const bool scrollToLatest = rendererDiagnosticsLogFollow_ &&
        (updated || followChanged || searchChanged || severityChanged);
    const int count = static_cast<int>(matches.size());
    ImGuiListClipper clipper;
    clipper.Begin(count);
    if (scrollToLatest)
      clipper.IncludeItemByIndex(count - 1);
    while (clipper.Step()) {
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const auto &entry = entries[matches[row]];
        ImGui::PushID(static_cast<int>(entry.sequence));
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        const bool isWarning = entry.severity == RendererDiagnosticsSeverity::Warning;
        const bool isError = entry.severity >= RendererDiagnosticsSeverity::Error;
        if (isWarning || isError)
          ImGui::PushStyleColor(ImGuiCol_Text, isWarning ? ImVec4(1.0f, 0.73f, 0.35f, 1.0f)
                                                         : ImVec4(1.0f, 0.48f, 0.49f, 1.0f));
        if (ImGui::Selectable(SeverityLabel(entry.severity), entry.sequence == rendererDiagnosticsLogSelection_,
                              ImGuiSelectableFlags_SpanAllColumns)) {
          rendererDiagnosticsLogSelection_ = entry.sequence;
        }
        if (isWarning || isError)
          ImGui::PopStyleColor();
        if (scrollToLatest && row == count - 1)
          ImGui::SetScrollHereY(1.0f);

        ImGui::TableSetColumnIndex(1);
        const std::string_view message = entry.message;
        const std::string line = std::format("{}  {}", entry.source, message.substr(0, message.find('\n')));
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }

  const auto selected = std::ranges::find_if(matches, [&](size_t index) {
    return entries[index].sequence == rendererDiagnosticsLogSelection_;
  });
  if (selected != matches.end()) {
    const auto &entry = entries[*selected];
    ImGui::SeparatorText("Selected message");
    ImGui::TextWrapped("%s | %s | %s", entry.source.c_str(), SeverityLabel(entry.severity),
                       LogTimestamp(entry).c_str());
    if (ImGui::SmallButton("Copy message"))
      ImGui::SetClipboardText(FormatLogEntry(entry).c_str());
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(entry.message.c_str());
    ImGui::PopTextWrapPos();
  }
}

}  // namespace container::ui
