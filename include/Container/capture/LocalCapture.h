#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>

namespace container::capture {

inline constexpr uint32_t protocolVersion = 1;

enum class ErrorCode {
  IncompatibleVersion,
  InvalidRecipe,
  UnavailableRuntime,
  Conflict,
  Io,
  RendererFailure,
  InvalidResult,
};

class CaptureError : public std::runtime_error {
 public:
  CaptureError(ErrorCode code, const std::string& message)
      : std::runtime_error(message), code_(code) {}
  [[nodiscard]] ErrorCode code() const noexcept { return code_; }

 private:
  ErrorCode code_;
};

[[nodiscard]] std::string_view errorCodeName(ErrorCode) noexcept;

struct Options {
  std::filesystem::path renderer;
  bool headless = true;
  bool validation = false;
  uint32_t version = protocolVersion;
};

enum class RunMode { New, Resume };

struct Progress {
  std::string state;
  uint32_t completed{};
  uint32_t total{};
  std::string current;
  std::string json;
};

// Invoked synchronously on the calling thread after the checkpoint is published.
// The record is owned by runBatch and is valid only for the duration of the callback.
using ProgressCallback = std::function<void(const Progress&)>;

// Validate the complete v1 recipe and the installed renderer, and return the batch manifest JSON.
[[nodiscard]] std::string validateRecipe(const std::filesystem::path& recipe, const Options& = {});

// Capture one sample at a time. Return 0 when complete or 130 after cooperative
// cancellation drains the active sample. Input and runtime errors throw CaptureError.
int runBatch(const std::filesystem::path& recipe, const std::filesystem::path& output,
             const Options& options = {}, RunMode mode = RunMode::New,
             std::stop_token stop = {}, const ProgressCallback& progress = {});

// Read the v1 checkpoint and optionally the ordered sample paths and states.
// A renderer is not needed to inspect results or to request cancellation.
[[nodiscard]] std::string inspectBatch(const std::filesystem::path& output, bool includeSamples = false);
// Reopen a committed sample and return its receipt after checking all artifact hashes.
[[nodiscard]] std::string readSample(const std::filesystem::path& output, std::string_view sampleId);
[[nodiscard]] bool cancelBatch(const std::filesystem::path& output);

} // namespace container::capture
