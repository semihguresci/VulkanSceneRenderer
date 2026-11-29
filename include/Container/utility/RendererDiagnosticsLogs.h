#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace container::log {

enum class RendererDiagnosticsSeverity { Trace, Debug, Info, Warning, Error, Critical };

struct RendererDiagnosticsLogEntry {
  uint64_t sequence{};
  RendererDiagnosticsSeverity severity{};
  std::string source;
  std::string message;
  int64_t epochMilliseconds{};
};

struct RendererDiagnosticsLogSnapshot {
  uint64_t sequence{};
  std::vector<RendererDiagnosticsLogEntry> entries;
};

struct RendererDiagnosticsLogCounts {
  std::size_t warnings{};
  std::size_t errors{};
};

// Counts the retained events without allocating or copying their text.
// Error and Critical entries both contribute to errors.
[[nodiscard]] RendererDiagnosticsLogCounts rendererDiagnosticsLogCounts();

// Returns the currently retained local events in ascending sequence order.
// Pass the previous snapshot's sequence to skip copying an unchanged history.
[[nodiscard]] std::optional<RendererDiagnosticsLogSnapshot> rendererDiagnosticsLogs(
    uint64_t afterSequence = 0);

// Captures debug messenger text locally, independently of the console and MCP log sinks.
void recordRendererDiagnosticsValidationMessage(RendererDiagnosticsSeverity severity,
                                                const char* message) noexcept;

}  // namespace container::log
