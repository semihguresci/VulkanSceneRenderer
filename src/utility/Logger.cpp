#include <Container/utility/Logger.h>
#include <Container/utility/RendererDiagnosticsLogs.h>
#include <Container/utility/RendererMcpLogs.h>
#include <Container/utility/VkResultToString.h>

#include <spdlog/sinks/base_sink.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>

namespace container::log {
namespace {

constexpr size_t kLocalLogCapacity = 384;
constexpr size_t kMaxLocalLogBytes = 2048;
constexpr std::string_view kReplacementCharacter = "\xef\xbf\xbd";
constexpr std::string_view kEllipsis = "\xe2\x80\xa6";

size_t LogCharacterWidth(std::string_view text) {
  const auto first = static_cast<unsigned char>(text.front());
  if ((first >= 0x20 && first <= 0x7e) || first == '\n' || first == '\t') return 1;
  if (first < 0xc2 || first > 0xf4) return 0;

  const size_t width = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
  if (text.size() < width) return 0;
  const auto second = static_cast<unsigned char>(text[1]);
  if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second > 0x9f) ||
      (first == 0xf0 && second < 0x90) || (first == 0xf4 && second > 0x8f)) return 0;
  for (size_t i = 1; i < width; ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80) return 0;
  }
  return width;
}

std::string DisplayLogMessage(std::string_view text, bool truncated) {
  const size_t contentLimit = kMaxLocalLogBytes - kEllipsis.size();
  std::string result;
  result.reserve(std::min(text.size(), kMaxLocalLogBytes));
  while (!text.empty()) {
    size_t consumed = 1;
    std::string_view character;
    if (text.front() == '\r') {
      consumed = text.starts_with("\r\n") ? 2 : 1;
      character = "\n";
    } else if (const size_t width = LogCharacterWidth(text)) {
      consumed = width;
      character = text.substr(0, width);
    } else {
      character = kReplacementCharacter;
    }
    if (character.size() > contentLimit - result.size()) {
      truncated = true;
      break;
    }
    result.append(character);
    text.remove_prefix(consumed);
  }
  if (truncated) result.append(kEllipsis);
  return result;
}

class RendererDiagnosticsLogStore {
 public:
  void append(RendererDiagnosticsSeverity severity, std::string_view source, std::string_view message,
              spdlog::log_clock::time_point time, bool truncated = false) {
    if (message.empty()) return;
    RendererDiagnosticsLogEntry entry{
        .severity = severity,
        .source = std::string(source),
        .message = DisplayLogMessage(message, truncated),
        .epochMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            time.time_since_epoch()).count()};
    const std::lock_guard lock(mutex_);
    entry.sequence = sequence_.load(std::memory_order_relaxed) + 1;
    entries_.push_back(std::move(entry));
    counts_.warnings += severity == RendererDiagnosticsSeverity::Warning;
    counts_.errors += severity >= RendererDiagnosticsSeverity::Error;
    if (entries_.size() > kLocalLogCapacity) {
      const auto removed = entries_.front().severity;
      counts_.warnings -= removed == RendererDiagnosticsSeverity::Warning;
      counts_.errors -= removed >= RendererDiagnosticsSeverity::Error;
      entries_.pop_front();
    }
    sequence_.store(entries_.back().sequence, std::memory_order_release);
  }

  RendererDiagnosticsLogCounts counts() {
    const std::lock_guard lock(mutex_);
    return counts_;
  }

  std::optional<RendererDiagnosticsLogSnapshot> snapshot(uint64_t afterSequence) {
    const auto published = sequence_.load(std::memory_order_acquire);
    if (published == 0 || published == afterSequence) return std::nullopt;
    const std::lock_guard lock(mutex_);
    return RendererDiagnosticsLogSnapshot{entries_.back().sequence, {entries_.begin(), entries_.end()}};
  }

 private:
  std::mutex mutex_;
  std::atomic<uint64_t> sequence_{};
  std::deque<RendererDiagnosticsLogEntry> entries_;
  RendererDiagnosticsLogCounts counts_;
};

RendererDiagnosticsLogStore& diagnosticsLogStore() {
  static RendererDiagnosticsLogStore store;
  return store;
}

class RendererDiagnosticsLogSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  explicit RendererDiagnosticsLogSink(RendererDiagnosticsLogStore& store) : store_(store) {
    set_level(spdlog::level::trace);
  }

 private:
  void sink_it_(const spdlog::details::log_msg& message) override {
    static constexpr std::array severities{RendererDiagnosticsSeverity::Trace,
        RendererDiagnosticsSeverity::Debug, RendererDiagnosticsSeverity::Info,
        RendererDiagnosticsSeverity::Warning, RendererDiagnosticsSeverity::Error,
        RendererDiagnosticsSeverity::Critical};
    static_assert(severities.size() == spdlog::level::off);
    if (message.level >= spdlog::level::off) return;
    store_.append(severities[static_cast<size_t>(message.level)],
                  {message.logger_name.data(), message.logger_name.size()},
                  {message.payload.data(), message.payload.size()}, message.time);
  }

  void flush_() override {}

  RendererDiagnosticsLogStore& store_;
};

class McpLogSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  McpLogSink() { set_level(spdlog::level::off); }

  void enable(bool enabled) {
    const std::lock_guard lock(mutex_);
    enabled_ = enabled;
    if (!enabled_) size_ = next_ = 0;
    set_level(enabled ? spdlog::level::info : spdlog::level::off);
  }

  std::vector<RendererMcpLogEntry> recent(size_t limit) {
    const std::lock_guard lock(mutex_);
    const auto count = std::min({limit, size_, size_t{32}});
    std::vector<RendererMcpLogEntry> result;
    result.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      const auto index = (next_ + entries_.size() - count + i) % entries_.size();
      result.push_back(entries_[index]);
    }
    return result;
  }

 private:
  void sink_it_(const spdlog::details::log_msg& message) override {
    if (!enabled_) return;
    const std::string_view source(message.logger_name.data(), message.logger_name.size());
    const std::string_view payload(message.payload.data(), message.payload.size());
    const auto level = spdlog::level::to_string_view(message.level);
    std::string_view event = message.level >= spdlog::level::err ? "Application error" :
        message.level >= spdlog::level::warn ? "Application warning" : "Application event";
    if (payload.starts_with("Failed to load model")) event = "Model load failed";
    else if (payload.starts_with("Loaded model")) event = "Model loaded";
    else if (payload.starts_with("Active render technique")) event = "Render technique changed";
    else if (payload.starts_with("Vulkan error")) event = "Vulkan operation failed";
    entries_[next_] = {source == "Vulkan" ? "Vulkan" : "Renderer",
        {level.data(), level.size()}, event,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            message.time.time_since_epoch()).count()};
    next_ = (next_ + 1) % entries_.size();
    size_ = std::min(size_ + 1, entries_.size());
  }
  void flush_() override {}

  std::array<RendererMcpLogEntry, 64> entries_{};
  size_t size_{}, next_{};
  bool enabled_{false};
};

std::shared_ptr<McpLogSink>& mcpLogSink() {
  static std::shared_ptr<McpLogSink> sink;
  return sink;
}

} // namespace

ContainerLogger& ContainerLogger::instance() {
  static ContainerLogger instance;
  return instance;
}

ContainerLogger::ContainerLogger() {
  // Create console sink
  auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
  console_sink->set_level(spdlog::level::trace);

  std::vector<SpdSink> sinks{console_sink,
      std::make_shared<RendererDiagnosticsLogSink>(diagnosticsLogStore())};
  const char* port = std::getenv("CONTAINER_MCP_PORT");
  const char* token = std::getenv("CONTAINER_MCP_TOKEN");
  if (port && *port && token && *token) {
    mcpLogSink() = std::make_shared<McpLogSink>();
    sinks.push_back(mcpLogSink());
  }
  renderer_logger_ = std::make_shared<spdlog::logger>("Renderer", sinks.begin(), sinks.end());
  vulkan_logger_ = std::make_shared<spdlog::logger>("Vulkan", sinks.begin(), sinks.end());

  // An embedding application's spdlog registry may already own these names.
  // Keep the loggers local and leave host registrations intact on unload.
  renderer_logger_->set_level(spdlog::level::trace);
  vulkan_logger_->set_level(spdlog::level::trace);
}

ContainerLogger::~ContainerLogger() = default;

SpdLogger& ContainerLogger::renderer() { return renderer_logger_; }
SpdLogger& ContainerLogger::vulkan() { return vulkan_logger_; }

RendererDiagnosticsLogCounts rendererDiagnosticsLogCounts() {
  return diagnosticsLogStore().counts();
}

std::optional<RendererDiagnosticsLogSnapshot> rendererDiagnosticsLogs(uint64_t afterSequence) {
  return diagnosticsLogStore().snapshot(afterSequence);
}

void recordRendererDiagnosticsValidationMessage(RendererDiagnosticsSeverity severity,
                                                const char* message) noexcept {
  if (!message || !*message) return;
  size_t length = 0;
  while (length < kMaxLocalLogBytes && message[length]) ++length;
  const bool truncated = length == kMaxLocalLogBytes && message[length] != '\0';
  try {
    diagnosticsLogStore().append(severity, "Vulkan validation", {message, length},
                                 spdlog::log_clock::now(), truncated);
  } catch (...) {
    // A failed diagnostic must not propagate into the Vulkan callback.
  }
}

void setRendererMcpLogCapture(bool enabled) {
  (void)ContainerLogger::instance();
  if (const auto& sink = mcpLogSink()) sink->enable(enabled);
}

std::vector<RendererMcpLogEntry> recentRendererMcpLogs(size_t limit) {
  (void)ContainerLogger::instance();
  const auto& sink = mcpLogSink();
  return sink ? sink->recent(limit) : std::vector<RendererMcpLogEntry>{};
}

void ContainerLogger::log_vk_result(VkResult result, std::string_view operation,
                                    const std::source_location& location) {
  if (result != VK_SUCCESS) {
    vulkan_logger_->error("Vulkan error in {} ({}:{}): {} ({})", operation,
                          location.file_name(), location.line(),
                          container::gpu::vkResultToString(result),
                          static_cast<int>(result));
  }
}

}  // namespace container::log
