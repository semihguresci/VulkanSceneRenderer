#include "Container/utility/AssistantSession.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace container::ui::assistant {
namespace {

using Json = nlohmann::json;
using namespace std::chrono_literals;
constexpr std::size_t kMaxReplyBytes = 1024 * 1024;
constexpr std::string_view kAnswerSurface = "assistant-gpu-timing-answer";
// Each explanation applies to any completed receipt. Numerical values are
// projected directly from the receipt, so the provider cannot reinterpret them.
constexpr std::array<std::string_view, 3> kSummaries{
    "The median describes a typical measured duration. The minimum and maximum show the observed spread.",
    "The minimum and maximum bound the sampled pass times. The median marks the middle of the ordered samples.",
    "These timings describe the selected pass for this run. The median summarizes a typical sample and the limits show the observed variation.",
};
constexpr std::string_view kInstruction =
    "Choose the explanation in the summary schema that best helps interpret this GPU pass measurement. "
    "The editor displays the measured values separately.";

bool letterOrDigit(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool validInput(const GpuTimingInput& input) {
  return !input.pass.empty() && input.pass.size() <= 128 &&
      std::ranges::all_of(input.pass, [](unsigned char c) {
        return letterOrDigit(c) || c == '_' || c == '-' || c == ' ';
      }) && input.samples > 0 && input.samples <= 240 &&
      std::isfinite(input.minMs) && std::isfinite(input.medianMs) && std::isfinite(input.maxMs) &&
      0 <= input.minMs && input.minMs <= input.medianMs && input.medianMs <= input.maxMs;
}

bool validModel(const Settings& settings) {
  return !settings.model.empty() && settings.model.size() <= 128 &&
      std::ranges::all_of(settings.model, [&settings](unsigned char c) {
        return letterOrDigit(c) || c == '-' || c == '_' || c == '.' ||
            (settings.provider == Provider::Local && (c == ':' || c == '/'));
      }) &&
      (settings.provider == Provider::Local || letterOrDigit(settings.model.front()));
}

Json parseJson(std::string_view bytes) {
  if (bytes.size() > kMaxReplyBytes) return Json(Json::value_t::discarded);
  const auto checkDepth = [](int depth, Json::parse_event_t, Json&) {
    if (depth > 32) throw std::invalid_argument("Excessive JSON depth");
    return true;
  };
  return Json::parse(bytes, checkDepth, false);
}

const Json& member(const Json& value, std::string_view key) {
  static const Json absent;
  const auto item = value.find(key);
  return item == value.end() ? absent : *item;
}

std::string_view text(const Json& value) {
  return value.is_string() ? std::string_view(value.get_ref<const std::string&>()) : std::string_view{};
}

Json summarySchema() {
  return {{"type", "object"}, {"required", Json::array({"summary"})}, {"additionalProperties", false},
          {"properties", {{"summary", {{"type", "string"}, {"enum", kSummaries}}}}}};
}

HttpRequest providerRequest(const Settings& settings, const GpuTimingInput& input, std::string key) {
  const auto task = Json{{"question", "How should I interpret this GPU pass timing?"},
                         {"measurement", {{"passId", input.pass}, {"samples", input.samples},
                                          {"median", input.medianMs}, {"minimum", input.minMs},
                                          {"maximum", input.maxMs}, {"unit", "ms"}}}}.dump();
  const auto connectionTimeout = (std::min)(settings.timeout, std::chrono::milliseconds(5000));
  if (settings.provider == Provider::Gemini) {
    const Json body{{"systemInstruction", {{"parts", Json::array({{{"text", kInstruction}}})}}},
                    {"contents", Json::array({{{"role", "user"}, {"parts", Json::array({{{"text", task}}})}}})},
                    {"generationConfig", {{"candidateCount", 1}, {"maxOutputTokens", 1024},
                                          {"responseMimeType", "application/json"},
                                          {"responseJsonSchema", summarySchema()}}}};
    return {HttpTarget::Gemini,
            "https://generativelanguage.googleapis.com/v1beta/models/" + settings.model + ":generateContent",
            body.dump(), std::move(key), connectionTimeout, settings.timeout, kMaxReplyBytes};
  }
  const Json body{{"model", settings.model}, {"stream", false}, {"max_tokens", 256}, {"temperature", 0},
                  {"messages", Json::array({{{"role", "system"}, {"content", kInstruction}},
                                             {{"role", "user"}, {"content", task}}})},
                  {"response_format", {{"type", "json_schema"},
                                       {"json_schema", {{"name", "gpu_timing_answer"},
                                                        {"schema", summarySchema()}}}}}};
  return {HttpTarget::Loopback, "http://127.0.0.1:" + std::to_string(settings.localPort) + "/v1/chat/completions",
          body.dump(), {}, connectionTimeout, settings.timeout, kMaxReplyBytes};
}

std::string responseText(const Json& envelope, Provider provider) {
  if (provider == Provider::Local) {
    const auto& choices = member(envelope, "choices");
    if (!choices.is_array() || choices.size() != 1) return {};
    const auto reason = text(member(choices.front(), "finish_reason"));
    if (!reason.empty() && reason != "stop") return {};
    const auto& message = member(choices.front(), "message");
    if (!member(message, "tool_calls").empty()) return {};
    return std::string(text(member(message, "content")));
  }
  const auto& candidates = member(envelope, "candidates");
  if (!candidates.is_array() || candidates.size() != 1) return {};
  const auto reason = text(member(candidates.front(), "finishReason"));
  if (!reason.empty() && reason != "STOP") return {};
  const auto& parts = member(member(candidates.front(), "content"), "parts");
  if (!parts.is_array()) return {};
  std::string result;
  for (const auto& part : parts) {
    if (!part.is_object() || part.contains("functionCall")) return {};
    if (member(part, "thought") == true) continue;
    result += text(member(part, "text"));
  }
  return result;
}

Result invalidReply() { return {Status::Failed, "The model returned an invalid answer. Try another structured-output model."}; }
Result cancelled() { return {Status::Cancelled, "Request canceled."}; }

Result httpStatus(unsigned status, Provider provider) {
  if (status == 429) return {Status::Failed, "The provider rate limit or quota was reached. Try again later."};
  if (status == 401 || status == 403)
    return {Status::Failed, provider == Provider::Gemini ? "Gemini rejected the configured API key or its permissions."
                                                        : "The local server refused access. Check its configuration."};
  if (status == 404) return {Status::Failed, "The provider could not find the model or endpoint. Check the selected model."};
  if (status == 408 || status == 504) return {Status::Failed, "The request timed out. Try again."};
  if (status >= 500) return {Status::Failed, "The provider is unavailable. Try again later."};
  return {Status::Failed, "The provider rejected the request. Check that the selected model supports structured output."};
}

Result transportFailure(HttpFailure failure, Provider provider) {
  switch (failure) {
    case HttpFailure::Unavailable: return {Status::Failed, "Live assistant connections are unavailable in this build."};
    case HttpFailure::InvalidRequest: return {Status::Failed, "Check the selected model and connection settings."};
    case HttpFailure::Timeout: return {Status::Failed, "The request timed out. Try again."};
    case HttpFailure::Cancelled: return cancelled();
    case HttpFailure::ResponseTooLarge: return {Status::Failed, "The provider response exceeded the size limit."};
    case HttpFailure::Connection: break;
  }
  return {Status::Failed, provider == Provider::Local ? "Could not connect. Start llama.cpp on the selected loopback port."
                                                      : "Could not connect securely to Gemini. Check your connection."};
}

Json valueComponent(std::string_view id, std::string_view label, bool duration = false) {
  Json value{{"id", id}, {"component", "Value"}, {"label", label},
             {"value", {{"@path", "/" + std::string(id)}}}};
  if (duration) value["unit"] = "ms";
  return value;
}

bool publishAnswer(a2ui::SurfaceStore& store, const GpuTimingInput& input, std::string_view summary) {
  const auto generation = store.beginSession();
  const Json model{{"summary", summary}, {"pass", input.pass}, {"samples", input.samples},
                   {"medianMs", input.medianMs}, {"minMs", input.minMs}, {"maxMs", input.maxMs}};
  const auto components = Json::array({
      {{"id", "root"}, {"component", "Column"},
       {"children", Json::array({"summary", "pass", "samples", "medianMs", "minMs", "maxMs"})}},
      {{"id", "summary"}, {"component", "Text"}, {"text", {{"@path", "/summary"}}}},
      valueComponent("pass", "Measured GPU pass"),
      valueComponent("samples", "Samples"),
      valueComponent("medianMs", "Median", true),
      valueComponent("minMs", "Minimum", true),
      valueComponent("maxMs", "Maximum", true),
  });
  return store.apply(generation, {{"version", "1.0"}, {"createSurface", {
             {"surfaceId", kAnswerSurface}, {"catalogId", a2ui::kCatalogId}, {"dataModel", model}}}}) &&
         store.apply(generation, {{"version", "1.0"}, {"updateComponents", {
             {"surfaceId", kAnswerSurface}, {"components", components}}}});
}

} // namespace

std::optional<GpuTimingInput> parseGpuTimingReceipt(const Json& receipt) {
  const auto& samples = member(receipt, "samples");
  const auto& times = member(receipt, "milliseconds");
  if (text(member(receipt, "status")) != "complete" || !samples.is_number_integer() ||
      samples != member(receipt, "requestedSamples") || !times.is_object())
    return std::nullopt;
  const auto count = samples.get<double>();
  const auto& median = member(times, "median");
  const auto& minimum = member(times, "min");
  const auto& maximum = member(times, "max");
  if (count < 1 || count > 240 || !median.is_number() || !minimum.is_number() || !maximum.is_number())
    return std::nullopt;
  GpuTimingInput input{std::string(text(member(receipt, "timer"))), static_cast<uint32_t>(count),
                       median.get<double>(), minimum.get<double>(), maximum.get<double>()};
  return validInput(input) ? std::optional{std::move(input)} : std::nullopt;
}

std::string readGeminiKey() {
  const auto* key = std::getenv("CONTAINER_GEMINI_API_KEY");
  return key ? key : "";
}

Result requestAnswer(const Settings& settings, const GpuTimingInput& input, const Transport& transport,
                     std::stop_token stop, const KeyReader& keyReader) {
  if (stop.stop_requested()) return cancelled();
  if (!validInput(input)) return {Status::Failed, "Complete a GPU pass measurement before asking for an explanation."};
  if (!validModel(settings)) return {Status::Failed, "Enter a valid model name for the selected provider."};
  if ((settings.provider == Provider::Local && settings.localPort == 0) ||
      settings.timeout < 100ms || settings.timeout > 120s)
    return {Status::Failed, "Check the local port and request timeout."};
  try {
    auto key = settings.provider == Provider::Gemini && keyReader ? keyReader() : std::string{};
    if (settings.provider == Provider::Gemini && key.empty())
      return {Status::Failed, "Set CONTAINER_GEMINI_API_KEY in your user environment and restart the editor."};
    const auto request = providerRequest(settings, input, std::move(key));
    const auto reply = transport(request, stop);
    if (stop.stop_requested()) return cancelled();
    if (reply.statusCode < 200 || reply.statusCode >= 300) return httpStatus(reply.statusCode, settings.provider);
    try {
      const auto answer = parseJson(responseText(parseJson(reply.body), settings.provider));
      const auto summary = text(member(answer, "summary"));
      if (!answer.is_object() || answer.size() != 1 ||
          std::ranges::find(kSummaries, summary) == kSummaries.end() ||
          (!request.apiKey.empty() && summary.find(request.apiKey) != std::string_view::npos))
        return invalidReply();
      return {Status::Complete, std::string(summary)};
    } catch (const std::invalid_argument&) {
      return invalidReply();
    }
  } catch (const HttpError& error) {
    return stop.stop_requested() ? cancelled() : transportFailure(error.failure(), settings.provider);
  } catch (const std::exception&) {
    return stop.stop_requested() ? cancelled() : transportFailure(HttpFailure::Connection, settings.provider);
  }
}

Session::Session(Transport transport, KeyReader keyReader)
    : transport_(std::move(transport)), keyReader_(std::move(keyReader)) {}

bool Session::start(Settings settings, GpuTimingInput input) {
  if (busy()) return false;
  surfaces_.cancelSession();
  output_ = settings.output;
  input_ = input;
  try {
    std::promise<Result> promise;
    auto pending = promise.get_future();
    worker_ = std::jthread([settings = std::move(settings), input = std::move(input), transport = transport_,
                            keyReader = keyReader_, promise = std::move(promise)](std::stop_token stop) mutable {
      promise.set_value(requestAnswer(settings, input, transport, stop, keyReader));
    });
    pending_ = std::move(pending);
    result_ = {Status::Pending, "Waiting for the selected provider."};
    return true;
  } catch (const std::exception&) {
    result_ = {Status::Failed, "Could not start the provider request."};
    return false;
  }
}

void Session::poll() {
  if (!busy() || pending_.wait_for(0ms) != std::future_status::ready) return;
  auto answer = pending_.get();
  worker_.join();
  if (result_.status == Status::Cancelled) return;
  if (answer.status == Status::Complete && output_ == Output::Panel &&
      !publishAnswer(surfaces_, input_, answer.message)) {
    surfaces_.cancelSession();
    answer = {Status::Failed, "Could not display the structured answer. Try Text output."};
  }
  result_ = std::move(answer);
}

void Session::cancel() {
  if (result_.status != Status::Pending) return;
  worker_.request_stop();
  result_ = cancelled();
}

} // namespace container::ui::assistant
