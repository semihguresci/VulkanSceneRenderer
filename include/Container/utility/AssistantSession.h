#pragma once

#include "Container/utility/A2uiSurface.h"
#include "Container/utility/AssistantHttpTransport.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace container::ui::assistant {

enum class Provider { Local, Gemini };
enum class Output { Text, Panel };
enum class Status { Idle, Pending, Complete, Cancelled, Failed };

struct GpuTimingInput {
  std::string pass;
  uint32_t samples{};
  double medianMs{}, minMs{}, maxMs{};
};

struct Settings {
  Provider provider{Provider::Local};
  std::string model;
  uint16_t localPort{8080};
  Output output{Output::Panel};
  std::chrono::milliseconds timeout{60000};
};

struct Result {
  Status status{Status::Idle};
  std::string message;
};

using Transport = std::function<HttpResponse(const HttpRequest&, std::stop_token)>;
using KeyReader = std::function<std::string()>;

[[nodiscard]] std::optional<GpuTimingInput> parseGpuTimingReceipt(const nlohmann::json& receipt);
[[nodiscard]] std::string readGeminiKey();
[[nodiscard]] Result requestAnswer(const Settings& settings, const GpuTimingInput& input,
                                   const Transport& transport = postAssistantJson, std::stop_token stop = {},
                                   const KeyReader& keyReader = readGeminiKey);

// The UI owns this session. The worker only returns a value and has no access to the editor.
class Session {
public:
  explicit Session(Transport transport = postAssistantJson, KeyReader keyReader = readGeminiKey);
  bool start(Settings settings, GpuTimingInput input);
  void poll();
  void cancel();
  [[nodiscard]] bool busy() const noexcept { return pending_.valid(); }
  [[nodiscard]] const Result& result() const noexcept { return result_; }
  [[nodiscard]] a2ui::SurfaceStore& surfaces() noexcept { return surfaces_; }

private:
  Transport transport_;
  KeyReader keyReader_;
  Result result_;
  a2ui::SurfaceStore surfaces_;
  GpuTimingInput input_;
  Output output_{Output::Panel};
  std::future<Result> pending_;
  std::jthread worker_;
};

} // namespace container::ui::assistant
