#include "Container/utility/GuiManager.h"

#include <imgui.h>
#include <imgui_internal.h>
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
constexpr int kWarningsAndErrorsIndex = 1;
static_assert(kMinimumSeverity[kWarningsAndErrorsIndex] == RendererDiagnosticsSeverity::Warning);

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

std::string LogTime(const RendererDiagnosticsLogEntry &entry) {
  const std::chrono::sys_time<std::chrono::milliseconds> time{
      std::chrono::milliseconds{entry.epochMilliseconds}};
  return std::format("{:%T}", std::chrono::floor<std::chrono::seconds>(time));
}

std::string FormatLogEntry(const RendererDiagnosticsLogEntry &entry) {
  return std::format("{} [{}] [{}] {}", LogTimestamp(entry), SeverityLabel(entry.severity),
                     entry.source, entry.message);
}

const char *LogSourceLabel(const std::string &source) {
  return source.empty() ? "Unknown source" : source.c_str();
}

void DrawLogPreview(std::string_view text) {
  if (text.empty()) {
    ImGui::TextUnformatted("");
    return;
  }
  const float width = ImGui::GetContentRegionAvail().x;
  const auto size = ImGui::CalcTextSize(text.data(), text.data() + text.size());
  if (size.x <= width) {
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    return;
  }
  const auto position = ImGui::GetCursorScreenPos();
  ImGui::Dummy({std::max(0.0f, width), ImGui::GetTextLineHeight()});
  if (width <= 0.0f)
    return;
  const auto right = position.x + width;
  ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), position, {right, position.y + size.y}, right,
                           text.data(), text.data() + text.size(), &size);
}

bool SameLogEvent(const RendererDiagnosticsLogEntry &first, const RendererDiagnosticsLogEntry &second) {
  return first.severity == second.severity && first.source == second.source && first.message == second.message;
}

}  // namespace

void GuiManager::openRendererDiagnosticsWarnings() {
  rendererDiagnosticsLogSeverity_ = kWarningsAndErrorsIndex;
  rendererDiagnosticsLogSearch_.clear();
  rendererDiagnosticsLogSourceFilter_.reset();
  rendererDiagnosticsLogSelection_ = 0;
  rendererDiagnosticsLogJumpRequested_ = true;
  openRendererDiagnostics(RendererDiagnosticsTab::Logs);
}

std::string GuiManager::buildRendererDiagnosticsReportLogs() const {
  const auto snapshot = log::rendererDiagnosticsLogs();
  if (!snapshot)
    return {};
  const auto &entries = snapshot->entries;
  constexpr size_t warningLimit = 40;
  size_t start = entries.size();
  size_t remaining = warningLimit;
  while (start > 0 && remaining > 0) {
    if (entries[--start].severity >= RendererDiagnosticsSeverity::Warning)
      --remaining;
  }
  std::string report;
  for (size_t index = start; index < entries.size(); ++index) {
    if (entries[index].severity >= RendererDiagnosticsSeverity::Warning) {
      report += FormatLogEntry(entries[index]);
      report += '\n';
    }
  }
  return report;
}

void GuiManager::drawRendererDiagnosticsLogs() {
  const bool jumpRequested = std::exchange(rendererDiagnosticsLogJumpRequested_, false);
  bool updated = false;
  if (auto snapshot = log::rendererDiagnosticsLogs(rendererDiagnosticsLogs_.sequence)) {
    rendererDiagnosticsLogs_ = std::move(*snapshot);
    rendererDiagnosticsLogSources_.clear();
    for (const auto &entry : rendererDiagnosticsLogs_.entries)
      rendererDiagnosticsLogSources_.push_back(entry.source);
    std::ranges::sort(rendererDiagnosticsLogSources_);
    const auto duplicates = std::ranges::unique(rendererDiagnosticsLogSources_);
    rendererDiagnosticsLogSources_.erase(duplicates.begin(), duplicates.end());
    updated = true;
  }

  const auto &style = ImGui::GetStyle();
  const auto sameLineIfFits = [&](const char *label) {
    const float contentRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const float width = ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= contentRight)
      ImGui::SameLine();
  };

  const float sectionWidth = ImGui::GetContentRegionAvail().x;
  const float rowHeight = ImGui::GetFrameHeightWithSpacing();
  const bool shallow = ImGui::GetContentRegionAvail().y < rowHeight * 10.0f;
  const char *optionsLabel = "Options###LogFilters";
  const float optionsWidth = ImGui::CalcTextSize(optionsLabel, nullptr, true).x + 2.0f * style.FramePadding.x;
  const float searchWidth = sectionWidth - optionsWidth - style.ItemSpacing.x;
  const bool inlineOptions = shallow && searchWidth >= ImGui::CalcTextSize("Search logs").x + 2.0f * style.FramePadding.x;
  ImGui::SetNextItemWidth(inlineOptions ? searchWidth : -FLT_MIN);
  const bool searchChanged = ImGui::InputTextWithHint(
      "##LogSearch", shallow ? "Search logs" : "Search source or message", &rendererDiagnosticsLogSearch_);
  const float comboChrome = ImGui::GetFrameHeight() + style.FramePadding.x * 2.0f;
  const float severityWidth = ImGui::CalcTextSize("Warnings and errors").x + comboChrome;
  const float sourceWidth = ImGui::CalcTextSize("All sources").x + comboChrome;
  const bool compactFilters = shallow || sectionWidth < severityWidth + style.ItemSpacing.x + sourceWidth;
  auto &sourceFilter = rendererDiagnosticsLogSourceFilter_;
  const bool filtersActive = !rendererDiagnosticsLogSearch_.empty() || rendererDiagnosticsLogSeverity_ != 0 || sourceFilter;
  bool drawFilters = true;
  if (compactFilters) {
    if (inlineOptions) ImGui::SameLine();
    const bool pressed = shallow ? ImGui::Button(optionsLabel)
                                 : ImGui::SmallButton(filtersActive ? "Filters active###LogFilters" : "Filters###LogFilters");
    if (pressed)
      ImGui::OpenPopup("##LogFilterOptions");
    ImGui::SetItemTooltip(shallow ? "Filters, follow, jump and copy" : "Change log severity, source and grouping.");
    const float popupWidth = std::min(250.0f * style.FontScaleDpi, ImGui::GetMainViewport()->WorkSize.x);
    ImGui::SetNextWindowSizeConstraints({popupWidth, 0.0f}, {popupWidth, FLT_MAX});
    drawFilters = ImGui::BeginPopup("##LogFilterOptions");
  }
  bool severityChanged{}, sourceChanged{}, groupingChanged{}, reset{};
  if (drawFilters) {
    ImGui::SetNextItemWidth(compactFilters ? -FLT_MIN : severityWidth);
    severityChanged = ImGui::Combo(
        "##LogSeverity", &rendererDiagnosticsLogSeverity_,
        "Info and above\0Warnings and errors\0Errors only\0All levels\0");
    ImGui::SetItemTooltip("Minimum log severity");
    if (!compactFilters)
      ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##LogSource", sourceFilter ? LogSourceLabel(*sourceFilter) : "All sources")) {
      if (ImGui::Selectable("All sources###LogSourceAll", !sourceFilter)) {
        sourceFilter.reset();
        sourceChanged = true;
      }
      for (const auto &source : rendererDiagnosticsLogSources_) {
        ImGui::PushID(source.c_str());
        if (ImGui::Selectable(LogSourceLabel(source), sourceFilter == source)) {
          sourceFilter = source;
          sourceChanged = true;
        }
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    groupingChanged = ImGui::Checkbox("Group repeats", &rendererDiagnosticsLogGroupRepeats_);
    ImGui::SetItemTooltip("Group consecutive messages with identical severity, source and text.");
    sameLineIfFits("Reset filters");
    ImGui::BeginDisabled(!filtersActive);
    reset = ImGui::SmallButton("Reset filters");
    ImGui::EndDisabled();
    if (compactFilters && !shallow)
      ImGui::EndPopup();
  }
  if (reset) {
    rendererDiagnosticsLogSearch_.clear();
    rendererDiagnosticsLogSeverity_ = 0;
    sourceFilter.reset();
  }

  const auto &entries = rendererDiagnosticsLogs_.entries;
  auto &matches = rendererDiagnosticsLogMatches_;
  auto &groups = rendererDiagnosticsLogGroups_;
  const bool filtersChanged = jumpRequested || searchChanged || severityChanged || sourceChanged || reset;
  if (updated || filtersChanged || groupingChanged) {
    matches.clear();
    groups.clear();
    for (size_t index = 0; index < entries.size(); ++index) {
      const auto &entry = entries[index];
      if (entry.severity >= kMinimumSeverity[rendererDiagnosticsLogSeverity_] && (!sourceFilter || entry.source == *sourceFilter) &&
          (MatchesLogText(entry.source, rendererDiagnosticsLogSearch_) ||
           MatchesLogText(entry.message, rendererDiagnosticsLogSearch_))) {
        matches.push_back(index);
        if (rendererDiagnosticsLogGroupRepeats_ && !groups.empty() && groups.back().last + 1 == index &&
            SameLogEvent(entries[groups.back().first], entry)) {
          groups.back().last = index;
        } else {
          groups.push_back({index, index});
        }
      }
    }
  }

  bool followChanged = false;
  bool jumpToLatest = jumpRequested;
  if (!shallow || drawFilters) {
    if (shallow) ImGui::Separator();
    followChanged = ImGui::Checkbox("Follow latest", &rendererDiagnosticsLogFollow_);
    sameLineIfFits("Jump to latest");
    ImGui::BeginDisabled(matches.empty());
    jumpToLatest |= ImGui::SmallButton("Jump to latest");
    ImGui::EndDisabled();
    sameLineIfFits("Copy filtered");
    ImGui::BeginDisabled(matches.empty());
    if (ImGui::SmallButton("Copy filtered")) {
      std::string report;
      for (const auto index : matches) {
        report += FormatLogEntry(entries[index]);
        report += '\n';
      }
      ImGui::SetClipboardText(report.c_str());
    }
    ImGui::EndDisabled();
    if (groups.size() < matches.size())
      ImGui::TextWrapped("%zu rows from %zu of %zu recent messages", groups.size(), matches.size(), entries.size());
    else
      ImGui::TextWrapped("%zu of %zu recent messages", matches.size(), entries.size());
    if (shallow) ImGui::EndPopup();
  }

  const auto available = ImGui::GetContentRegionAvail();
  const float fontSize = ImGui::GetFontSize();
  const bool sideBySide = !shallow && available.x >= 60.0f * fontSize && available.y >= 8.0f * rowHeight;
  const bool stacked = !sideBySide && !shallow && available.y >= 5.0f * rowHeight;
  const bool inlineDetails = sideBySide || stacked;
  const float bodyHeight = std::max(rowHeight, available.y);
  const float listHeight = stacked ? bodyHeight * 0.55f : bodyHeight;
  const float listWidth = sideBySide ? (available.x - style.ItemSpacing.x) * 0.60f : 0.0f;
  const ImVec2 listSize(listWidth, listHeight);
  const bool showCount = rendererDiagnosticsLogGroupRepeats_ &&
      (sideBySide || available.x >= ImGui::CalcTextSize("WarningCountMessage").x * 1.8f);

  constexpr auto flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
  bool openDetails = false;
  bool selectionChanged = false;
  if (matches.empty()) {
    if (ImGui::BeginChild("##RendererLogEmptyList", listSize)) {
      ImGui::TextWrapped("%s", entries.empty() ? "Waiting for renderer messages."
                                             : "No messages match the current filters.");
    }
    ImGui::EndChild();
  } else if (ImGui::BeginTable("##RendererLogEntries", 2 + (sideBySide ? 2 : 0) + (showCount ? 1 : 0), flags, listSize)) {
    ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Warning").x);
    if (sideBySide) {
      ImGui::TableSetupColumn("Time (UTC)", ImGuiTableColumnFlags_WidthFixed,
                              std::max(ImGui::CalcTextSize("Time (UTC)").x, ImGui::CalcTextSize("00:00:00").x));
      ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthFixed, 8.0f * fontSize);
    }
    if (showCount)
      ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Count").x);
    ImGui::TableSetupColumn("Message", ImGuiTableColumnFlags_WidthStretch);
    if (listHeight >= rowHeight * 2.0f) {
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
    }

    if (ImGui::IsWindowHovered()) {
      const auto &io = ImGui::GetIO();
      const float right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth();
      const bool draggingScrollbar = ImGui::GetScrollMaxY() > 0.0f && ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
                                     io.MousePos.x >= right - style.ScrollbarSize;
      if (io.MouseWheel != 0.0f || draggingScrollbar)
        rendererDiagnosticsLogFollow_ = false;
    }
    const bool scrollToLatest = jumpToLatest || (rendererDiagnosticsLogFollow_ &&
        (updated || followChanged || filtersChanged || groupingChanged));
    const int count = static_cast<int>(groups.size());
    ImGuiListClipper clipper;
    clipper.Begin(count);
    if (scrollToLatest)
      clipper.IncludeItemByIndex(count - 1);
    while (clipper.Step()) {
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const auto &group = groups[row];
        const auto &entry = entries[group.last];
        const size_t occurrences = group.last - group.first + 1;
        const bool selected = entries[group.first].sequence <= rendererDiagnosticsLogSelection_ &&
                              rendererDiagnosticsLogSelection_ <= entry.sequence;
        ImGui::PushID(static_cast<int>(entries[group.first].sequence));
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        const bool isWarning = entry.severity == RendererDiagnosticsSeverity::Warning;
        const bool isError = entry.severity >= RendererDiagnosticsSeverity::Error;
        if (isWarning || isError)
          ImGui::PushStyleColor(ImGuiCol_Text, isWarning ? ImVec4(1.0f, 0.73f, 0.35f, 1.0f)
                                                         : ImVec4(1.0f, 0.48f, 0.49f, 1.0f));
        if (ImGui::Selectable(SeverityLabel(entry.severity), selected,
                              ImGuiSelectableFlags_SpanAllColumns)) {
          selectionChanged = rendererDiagnosticsLogSelection_ != entry.sequence;
          rendererDiagnosticsLogSelection_ = entry.sequence;
          rendererDiagnosticsLogFollow_ = false;
          openDetails = !inlineDetails;
        }
        if (isWarning || isError)
          ImGui::PopStyleColor();
        if (scrollToLatest && (jumpToLatest || rendererDiagnosticsLogFollow_) && row == count - 1)
          ImGui::SetScrollHereY(1.0f);

        if (sideBySide) {
          ImGui::TableNextColumn();
          ImGui::TextUnformatted(LogTime(entry).c_str());
          ImGui::TableNextColumn();
          DrawLogPreview(LogSourceLabel(entry.source));
        }
        if (showCount) {
          ImGui::TableNextColumn();
          ImGui::TextDisabled("%zu", occurrences);
        }
        ImGui::TableNextColumn();
        const std::string_view message = entry.message;
        const std::string_view firstLine = message.substr(0, message.find_first_of("\r\n"));
        const auto suffix = firstLine.size() < message.size() ? "…" : "";
        if (sideBySide && firstLine.size() == message.size())
          DrawLogPreview(firstLine);
        else if (sideBySide)
          DrawLogPreview(std::format("{}{}", firstLine, suffix));
        else if (!showCount && occurrences > 1)
          DrawLogPreview(std::format("{}x  {}  {}{}", occurrences, LogSourceLabel(entry.source), firstLine, suffix));
        else
          DrawLogPreview(std::format("{}  {}{}", LogSourceLabel(entry.source), firstLine, suffix));
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }

  const auto selected = std::ranges::find_if(groups, [&](const auto &group) {
    return entries[group.first].sequence <= rendererDiagnosticsLogSelection_ &&
           rendererDiagnosticsLogSelection_ <= entries[group.last].sequence;
  });
  const auto drawDetails = [&] {
    ImGui::SeparatorText("Selected message");
    if (selected == groups.end()) {
      ImGui::TextWrapped("%s", rendererDiagnosticsLogSelection_
                                  ? "The selected message is no longer in the matching history."
                                  : "Select a log entry to read its full message.");
      return;
    }
    const auto &first = entries[selected->first];
    const auto &last = entries[selected->last];
    const auto pinned = std::ranges::lower_bound(entries.begin() + selected->first, entries.begin() + selected->last + 1,
                                                 rendererDiagnosticsLogSelection_, {}, &RendererDiagnosticsLogEntry::sequence);
    const auto &entry = *pinned;
    if (selected->first == selected->last) {
      ImGui::TextWrapped("%s | %s | %s", LogSourceLabel(entry.source), SeverityLabel(entry.severity),
                         LogTimestamp(entry).c_str());
    } else {
      ImGui::TextWrapped("%s | %s | %zu occurrences", LogSourceLabel(entry.source), SeverityLabel(entry.severity),
                         selected->last - selected->first + 1);
      ImGui::TextWrapped("First %s", LogTimestamp(first).c_str());
      ImGui::TextWrapped("Latest %s", LogTimestamp(last).c_str());
    }
    if (ImGui::SmallButton("Copy message"))
      ImGui::SetClipboardText(FormatLogEntry(entry).c_str());
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(entry.message.c_str());
    ImGui::PopTextWrapPos();
  };

  constexpr auto detailsPopup = "##RendererLogMessage";
  if (openDetails) ImGui::OpenPopup(detailsPopup);
  if (ImGui::IsPopupOpen(detailsPopup)) {
    const auto size = ImGui::GetMainViewport()->WorkSize;
    const float maxWidth = std::max(1.0f, std::min(440.0f * style.FontScaleDpi, size.x));
    const float minWidth = std::min(260.0f * style.FontScaleDpi, maxWidth);
    ImGui::SetNextWindowSizeConstraints({minWidth, 0.0f}, {maxWidth, std::max(1.0f, size.y)});
    if (ImGui::BeginPopup(detailsPopup)) {
      drawDetails();
      ImGui::EndPopup();
    }
  } else if (inlineDetails) {
    if (sideBySide)
      ImGui::SameLine();
    if (selectionChanged)
      ImGui::SetNextWindowScroll({0.0f, 0.0f});
    const float detailHeight = sideBySide ? bodyHeight : std::max(rowHeight, ImGui::GetContentRegionAvail().y);
    if (ImGui::BeginChild("##RendererLogDetails", {0.0f, detailHeight}, ImGuiChildFlags_Borders))
      drawDetails();
    ImGui::EndChild();
  }
}

}  // namespace container::ui
