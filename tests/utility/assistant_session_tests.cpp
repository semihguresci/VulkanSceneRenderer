#include "Container/utility/AssistantSession.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace assistant = container::ui::assistant;
namespace a2ui = container::ui::a2ui;
using Json = nlohmann::json;
using namespace std::chrono_literals;

constexpr auto kAnswerSurface = "assistant-gpu-timing-answer";
constexpr auto kFixtureSummary =
    "The median describes a typical measured duration. The minimum and maximum show the observed spread.";
constexpr auto kBoundsSummary =
    "The minimum and maximum bound the sampled pass times. The median marks the middle of the ordered samples.";
constexpr auto kRunSummary =
    "These timings describe the selected pass for this run. The median summarizes a typical sample and the limits show the observed variation.";
constexpr auto kGeminiFixtureKey = "unit-test-gemini-key";
constexpr auto kPrivatePath = "F:/private-site/client-model.ifc";
constexpr auto kPrivateCamera = "unsent-camera-frame";
constexpr auto kPrivateNotes = "unsent-project-notes";

Json recordedReceipt() {
  return {{"status", "complete"}, {"timer", "Lighting"}, {"samples", 4}, {"requestedSamples", 4},
          {"milliseconds", {{"median", 6.0}, {"min", 2.0}, {"max", 10.0}}},
          {"context", {{"model", kPrivatePath}, {"cameraFrame", kPrivateCamera}, {"notes", kPrivateNotes}}}};
}

assistant::GpuTimingInput fixtureInput() {
  return {"Lighting", 4, 6, 2, 10};
}

assistant::Settings localSettings(assistant::Output output = assistant::Output::Panel) {
  return {.provider = assistant::Provider::Local, .model = "renderer-fixture", .localPort = 41317,
          .output = output, .timeout = 5s};
}

assistant::Settings geminiSettings() {
  return {.provider = assistant::Provider::Gemini, .model = "gemini-fixture",
          .output = assistant::Output::Text, .timeout = 5s};
}

std::string recordedLocalResponse(const Json& answer = {{"summary", kFixtureSummary}}) {
  return Json{{"choices", Json::array({{{"message", {{"role", "assistant"},
                                                    {"content", answer.dump()}}}}})}}.dump();
}

std::string recordedGeminiResponse(const Json& answer = {{"summary", kFixtureSummary}}) {
  const Json parts = Json::array({{{"text", answer.dump()}}});
  return Json{{"candidates", Json::array({{{"content", {{"role", "model"}, {"parts", parts}}}}})}}.dump();
}

void checkDisclosedMeasurement(const Json& content) {
  ASSERT_TRUE(content.is_object());
  ASSERT_EQ(content.size(), 2u);
  EXPECT_FALSE(content.at("question").get<std::string>().empty());
  EXPECT_EQ(content.at("measurement"),
            (Json{{"passId", "Lighting"}, {"samples", 4}, {"median", 6.0},
                  {"minimum", 2.0}, {"maximum", 10.0}, {"unit", "ms"}}));
}

void checkPrivateContextExcluded(const std::string& body) {
  for (const auto* marker : {kPrivatePath, kPrivateCamera, kPrivateNotes, kGeminiFixtureKey}) {
    EXPECT_EQ(body.find(marker), std::string::npos);
  }
}

void checkAnswerSchema(const Json& schema) {
  EXPECT_EQ(schema.at("type"), "object");
  EXPECT_EQ(schema.at("required"), Json::array({"summary"}));
  EXPECT_EQ(schema.at("additionalProperties"), false);
  ASSERT_EQ(schema.at("properties").size(), 1u);
  const auto& summary = schema.at("properties").at("summary");
  EXPECT_EQ(summary.at("type"), "string");
  EXPECT_EQ(summary.at("enum"), Json::array({kFixtureSummary, kBoundsSummary, kRunSummary}));
}

bool awaitCompletion(assistant::Session& session, std::chrono::milliseconds timeout = 2s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    session.poll();
    if (!session.busy()) return true;
    std::this_thread::sleep_for(2ms);
  }
  session.poll();
  return !session.busy();
}

void checkPanel(assistant::Session& session, std::string_view summary = kFixtureSummary) {
  const auto& store = session.surfaces();
  ASSERT_EQ(store.surfaces().size(), 1u);
  const auto& surface = store.surfaces().at(kAnswerSurface);
  const auto& components = surface.components;
  ASSERT_TRUE(components.contains("root"));
  EXPECT_EQ(components.at("root").type, a2ui::ComponentType::Column);
  EXPECT_EQ(components.at("root").children,
            (std::vector<std::string>{"summary", "pass", "samples", "medianMs", "minMs", "maxMs"}));
  const auto checkBinding = [&](const char* id, a2ui::ComponentType type,
                                const Json& value, std::string_view label = {}, std::string_view unit = {}) {
    const auto& component = components.at(id);
    EXPECT_EQ(component.type, type) << id;
    EXPECT_EQ(component.label, label) << id;
    EXPECT_EQ(component.unit.value_or(""), unit) << id;
    const auto* resolved = store.resolve(surface, component.value);
    ASSERT_NE(resolved, nullptr) << id;
    EXPECT_EQ(*resolved, value) << id;
  };
  checkBinding("summary", a2ui::ComponentType::Text, std::string(summary));
  checkBinding("pass", a2ui::ComponentType::Value, "Lighting", "Measured GPU pass");
  checkBinding("samples", a2ui::ComponentType::Value, 4, "Samples");
  checkBinding("medianMs", a2ui::ComponentType::Value, 6.0, "Median", "ms");
  checkBinding("minMs", a2ui::ComponentType::Value, 2.0, "Minimum", "ms");
  checkBinding("maxMs", a2ui::ComponentType::Value, 10.0, "Maximum", "ms");
}

TEST(AssistantSession, TypedReceiptKeepsOnlyFiniteCompleteMeasurementFields) {
  const auto receipt = recordedReceipt();
  const auto parsed = assistant::parseGpuTimingReceipt(receipt);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->pass, "Lighting");
  EXPECT_EQ(parsed->samples, 4u);
  EXPECT_EQ(parsed->medianMs, 6.0);
  EXPECT_EQ(parsed->minMs, 2.0);
  EXPECT_EQ(parsed->maxMs, 10.0);

  for (const auto* status : {"running", "cancelled", "timedOut", "unavailable"}) {
    auto invalid = receipt;
    invalid["status"] = status;
    EXPECT_FALSE(assistant::parseGpuTimingReceipt(invalid)) << status;
  }
  for (const Json& count : Json::array({0, -1, 5, 4.5, "4"})) {
    auto invalid = receipt;
    invalid["samples"] = count;
    EXPECT_FALSE(assistant::parseGpuTimingReceipt(invalid)) << count;
  }
  auto invalid = receipt;
  invalid["milliseconds"]["median"] = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(assistant::parseGpuTimingReceipt(invalid));
  invalid["milliseconds"]["median"] = 11;
  EXPECT_FALSE(assistant::parseGpuTimingReceipt(invalid));
  invalid["milliseconds"]["median"] = 6;
  invalid["milliseconds"].erase("min");
  EXPECT_FALSE(assistant::parseGpuTimingReceipt(invalid));
}

TEST(AssistantSession, RecordedLocalAndGeminiEnvelopesUseTheSameTypedInput) {
  const auto parsed = assistant::parseGpuTimingReceipt(recordedReceipt());
  ASSERT_TRUE(parsed);
  assistant::HttpRequest localRequest, geminiRequest;
  const auto local = assistant::requestAnswer(localSettings(assistant::Output::Text), *parsed,
      [&](const assistant::HttpRequest& request, std::stop_token) {
        localRequest = request;
        return assistant::HttpResponse{200, recordedLocalResponse()};
      }, {}, []() -> std::string {
        ADD_FAILURE() << "Local mode must not read the Gemini key.";
        return {};
      });
  const auto gemini = assistant::requestAnswer(geminiSettings(), *parsed,
      [&](const assistant::HttpRequest& request, std::stop_token) {
        geminiRequest = request;
        return assistant::HttpResponse{200, recordedGeminiResponse()};
      }, {}, [] { return std::string(kGeminiFixtureKey); });

  EXPECT_EQ(local.status, assistant::Status::Complete);
  EXPECT_EQ(gemini.status, assistant::Status::Complete);
  EXPECT_EQ(local.message, kFixtureSummary);
  EXPECT_EQ(gemini.message, local.message);
  EXPECT_EQ(localRequest.target, assistant::HttpTarget::Loopback);
  EXPECT_EQ(localRequest.endpoint, "http://127.0.0.1:41317/v1/chat/completions");
  EXPECT_TRUE(localRequest.apiKey.empty());
  EXPECT_EQ(localRequest.totalTimeout, 5s);
  EXPECT_EQ(geminiRequest.target, assistant::HttpTarget::Gemini);
  EXPECT_EQ(geminiRequest.endpoint,
            "https://generativelanguage.googleapis.com/v1beta/models/gemini-fixture:generateContent");
  EXPECT_EQ(geminiRequest.apiKey, kGeminiFixtureKey);
  EXPECT_EQ(geminiRequest.totalTimeout, 5s);
  checkPrivateContextExcluded(localRequest.body);
  checkPrivateContextExcluded(geminiRequest.body);
  EXPECT_EQ(geminiRequest.endpoint.find(kGeminiFixtureKey), std::string::npos);

  const auto localBody = Json::parse(localRequest.body);
  const auto& localMessages = localBody.at("messages");
  const auto localInput = Json::parse(localMessages.back().at("content").get<std::string>());
  EXPECT_EQ(localMessages.back().at("role"), "user");
  EXPECT_EQ(localBody.at("model"), "renderer-fixture");
  EXPECT_FALSE(localBody.at("stream").get<bool>());
  const auto& responseFormat = localBody.at("response_format");
  EXPECT_EQ(responseFormat.at("type"), "json_schema");
  checkAnswerSchema(responseFormat.at("json_schema").at("schema"));
  checkDisclosedMeasurement(localInput);

  const auto geminiBody = Json::parse(geminiRequest.body);
  const auto& geminiContent = geminiBody.at("contents").back();
  EXPECT_EQ(geminiContent.at("role"), "user");
  const auto geminiInput = Json::parse(geminiContent.at("parts").at(0).at("text").get<std::string>());
  EXPECT_EQ(geminiInput, localInput);
  const auto& generation = geminiBody.at("generationConfig");
  EXPECT_EQ(generation.at("responseMimeType"), "application/json");
  checkAnswerSchema(generation.at("responseJsonSchema"));
}

TEST(AssistantSession, MissingCredentialQuotaAndTimeoutReturnSafeFailures) {
  const auto privateResponse = std::string("provider-body-sensitive: ") + kGeminiFixtureKey;
  const auto missingKey = assistant::requestAnswer(geminiSettings(), fixtureInput(),
      [](const assistant::HttpRequest&, std::stop_token) {
        ADD_FAILURE() << "A request without a credential must not reach transport.";
        return assistant::HttpResponse{};
      }, {}, [] { return std::string{}; });
  ASSERT_EQ(missingKey.status, assistant::Status::Failed);
  EXPECT_NE(missingKey.message.find("CONTAINER_GEMINI_API_KEY"), std::string::npos);

  const auto quota = assistant::requestAnswer(geminiSettings(), fixtureInput(),
      [&](const assistant::HttpRequest&, std::stop_token) {
        return assistant::HttpResponse{429, privateResponse};
      }, {}, [] { return std::string(kGeminiFixtureKey); });
  EXPECT_EQ(quota.status, assistant::Status::Failed);
  EXPECT_NE(quota.message.find("quota"), std::string::npos);
  EXPECT_NE(quota.message, missingKey.message);
  EXPECT_EQ(quota.message.find(kGeminiFixtureKey), std::string::npos);
  EXPECT_EQ(quota.message.find("provider-body-sensitive"), std::string::npos);

  const auto timeout = assistant::requestAnswer(localSettings(), fixtureInput(),
      [](const assistant::HttpRequest&, std::stop_token) -> assistant::HttpResponse {
        throw assistant::HttpError(assistant::HttpFailure::Timeout);
      });
  EXPECT_EQ(timeout.status, assistant::Status::Failed);
  EXPECT_NE(timeout.message.find("timed out"), std::string::npos);
  EXPECT_NE(timeout.message, quota.message);

  auto hostileModel = geminiSettings();
  hostileModel.model = "../generateContent?key=example";
  auto privateInput = fixtureInput();
  privateInput.pass = kPrivatePath;
  for (const auto& result : {
           assistant::requestAnswer(hostileModel, fixtureInput(),
               [](const assistant::HttpRequest&, std::stop_token) {
                 ADD_FAILURE() << "An invalid remote model must not reach transport.";
                 return assistant::HttpResponse{};
               }, {}, []() -> std::string {
                 ADD_FAILURE() << "An invalid remote model must not read the Gemini key.";
                 return {};
               }),
           assistant::requestAnswer(localSettings(), privateInput,
               [](const assistant::HttpRequest&, std::stop_token) {
                 ADD_FAILURE() << "A document path is not a GPU pass ID.";
                 return assistant::HttpResponse{};
               })}) {
    EXPECT_EQ(result.status, assistant::Status::Failed);
  }

  std::stop_source cancelled;
  cancelled.request_stop();
  const auto stopped = assistant::requestAnswer(localSettings(), fixtureInput(),
      [](const assistant::HttpRequest&, std::stop_token) {
        ADD_FAILURE() << "Cancelled work must not reach transport.";
        return assistant::HttpResponse{};
      }, cancelled.get_token());
  EXPECT_EQ(stopped.status, assistant::Status::Cancelled);
}

TEST(AssistantSession, OnlyTheDeclaredSummaryCanBePublished) {
  for (const Json& invalid : Json::array({Json::object(), {{"summary", 6}}, {{"summary", ""}},
                                        {{"summary", "text"}, {"components", Json::array()}},
                                        {{"summary", "text"}, {"tool", "renderer_load_model"}}})) {
    const auto result = assistant::requestAnswer(localSettings(), fixtureInput(),
        [&](const assistant::HttpRequest&, std::stop_token) {
          return assistant::HttpResponse{200, recordedLocalResponse(invalid)};
        });
    EXPECT_EQ(result.status, assistant::Status::Failed) << invalid;
    EXPECT_FALSE(result.message.empty()) << invalid;
  }
  const auto invalidEnvelope = assistant::requestAnswer(geminiSettings(), fixtureInput(),
      [](const assistant::HttpRequest&, std::stop_token) {
        return assistant::HttpResponse{200, R"({"candidates":[{"content":{"parts":[{"functionCall":{"name":"renderer_load_model"}}]}}]})"};
      }, {}, [] { return std::string(kGeminiFixtureKey); });
  EXPECT_EQ(invalidEnvelope.status, assistant::Status::Failed);
  const auto localToolCall = assistant::requestAnswer(localSettings(), fixtureInput(),
      [](const assistant::HttpRequest&, std::stop_token) {
        Json response = Json::parse(recordedLocalResponse());
        response["choices"][0]["message"]["tool_calls"] = Json::array({{{"id", "untrusted-tool"}}});
        return assistant::HttpResponse{200, response.dump()};
      });
  EXPECT_EQ(localToolCall.status, assistant::Status::Failed);

  const auto secretEcho = assistant::requestAnswer(geminiSettings(), fixtureInput(),
      [](const assistant::HttpRequest&, std::stop_token) {
        return assistant::HttpResponse{200, recordedGeminiResponse({{"summary", kGeminiFixtureKey}})};
      }, {}, [] { return std::string(kGeminiFixtureKey); });
  EXPECT_EQ(secretEcho.status, assistant::Status::Failed);
  EXPECT_EQ(secretEcho.message.find(kGeminiFixtureKey), std::string::npos);
}

TEST(AssistantSession, ProvidersCanOnlySelectAnApprovedTimingExplanation) {
  for (const auto& settings : {localSettings(), geminiSettings()}) {
    const auto request = [&](const char* summary) {
      return assistant::requestAnswer(settings, fixtureInput(),
          [&](const assistant::HttpRequest&, std::stop_token) {
            const Json answer{{"summary", summary}};
            return assistant::HttpResponse{200, settings.provider == assistant::Provider::Gemini
                                                     ? recordedGeminiResponse(answer)
                                                     : recordedLocalResponse(answer)};
          }, {}, [] { return std::string(kGeminiFixtureKey); });
    };
    for (const auto* summary : {kFixtureSummary, kBoundsSummary, kRunSummary}) {
      const auto accepted = request(summary);
      EXPECT_EQ(accepted.status, assistant::Status::Complete);
      EXPECT_EQ(accepted.message, summary);
    }
    for (const auto* summary : {"The median was 2.0 ms.", "The median was \xC2\xBD ms.",
                                "The pass was surprisingly fast."}) {
      const auto rejected = request(summary);
      EXPECT_EQ(rejected.status, assistant::Status::Failed);
      EXPECT_FALSE(rejected.message.empty());
      EXPECT_EQ(rejected.message.find(summary), std::string::npos);
    }
  }
}

TEST(AssistantSession, PanelIsProjectedFromTypedReceiptAndTextNeedsNoSurface) {
  const assistant::Transport recording = [](const assistant::HttpRequest&, std::stop_token) {
    return assistant::HttpResponse{200, recordedLocalResponse()};
  };
  assistant::Session session(recording);
  EXPECT_EQ(session.result().status, assistant::Status::Idle);
  ASSERT_TRUE(session.start(localSettings(), fixtureInput()));
  ASSERT_TRUE(awaitCompletion(session));
  ASSERT_EQ(session.result().status, assistant::Status::Complete);
  EXPECT_EQ(session.result().message, kFixtureSummary);
  checkPanel(session);

  assistant::Session text(recording);
  ASSERT_TRUE(text.start(localSettings(assistant::Output::Text), fixtureInput()));
  ASSERT_TRUE(awaitCompletion(text));
  EXPECT_EQ(text.result().status, assistant::Status::Complete);
  EXPECT_EQ(text.result().message, kFixtureSummary);
  EXPECT_TRUE(text.surfaces().surfaces().empty());
}

TEST(AssistantSession, CancellationDropsAnInFlightResponseAndDoesNotContaminateTheNextRequest) {
  std::promise<void> entered;
  auto signal = entered.get_future();
  std::mutex mutex;
  std::condition_variable_any waiting;
  std::atomic_int calls{};
  std::atomic_bool stopObserved{};
  assistant::Session session([&](const assistant::HttpRequest&, std::stop_token token) {
    if (++calls == 1) {
      entered.set_value();
      std::unique_lock lock(mutex);
      waiting.wait_for(lock, token, 3s, [] { return false; });
      stopObserved = token.stop_requested();
      return assistant::HttpResponse{200, recordedLocalResponse({{"summary", "Cancelled response."}})};
    }
    return assistant::HttpResponse{200, recordedLocalResponse()};
  });
  ASSERT_TRUE(session.start(localSettings(), fixtureInput()));
  ASSERT_EQ(signal.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(session.busy());
  EXPECT_EQ(session.result().status, assistant::Status::Pending);
  EXPECT_FALSE(session.start(localSettings(), fixtureInput()));
  session.cancel();
  ASSERT_TRUE(awaitCompletion(session));
  EXPECT_EQ(session.result().status, assistant::Status::Cancelled);
  EXPECT_TRUE(stopObserved.load());
  EXPECT_TRUE(session.surfaces().surfaces().empty());

  ASSERT_TRUE(session.start(localSettings(), fixtureInput()));
  ASSERT_TRUE(awaitCompletion(session));
  EXPECT_EQ(session.result().status, assistant::Status::Complete);
  checkPanel(session);
}

TEST(AssistantSessionLive, ConfiguredLocalModelAnswersTheRecordedTypedRequest) {
  const auto* port = std::getenv("CONTAINER_TEST_LOCAL_ASSISTANT_PORT");
  const auto* model = std::getenv("CONTAINER_TEST_LOCAL_ASSISTANT_MODEL");
  if (!port || !*port || !model || !*model)
    GTEST_SKIP() << "Set the explicit local test model and loopback port to exercise local inference.";
  ASSERT_TRUE(assistant::assistantHttpAvailable()) << "The assistant HTTP transport is unavailable in this build.";
  auto settings = localSettings();
  settings.model = model;
  settings.timeout = 45s;
  const std::string_view portText(port);
  const auto [end, error] = std::from_chars(portText.data(), portText.data() + portText.size(), settings.localPort);
  ASSERT_EQ(error, std::errc{});
  ASSERT_EQ(end, portText.data() + portText.size());
  ASSERT_NE(settings.localPort, 0u);
  const auto parsed = assistant::parseGpuTimingReceipt(recordedReceipt());
  ASSERT_TRUE(parsed);
  assistant::Session session;
  ASSERT_TRUE(session.start(settings, *parsed));
  ASSERT_TRUE(awaitCompletion(session, 50s));
  ASSERT_EQ(session.result().status, assistant::Status::Complete) << session.result().message;
  EXPECT_FALSE(session.result().message.empty());
  checkPanel(session, session.result().message);
}

TEST(AssistantSessionLive, ExplicitlyEnabledGeminiAnswersTheRecordedTypedRequest) {
  const auto* enabled = std::getenv("CONTAINER_TEST_GEMINI");
  if (!enabled || std::string_view(enabled) != "1")
    GTEST_SKIP() << "Set CONTAINER_TEST_GEMINI=1 to explicitly allow the remote test.";
  const auto* model = std::getenv("CONTAINER_TEST_GEMINI_MODEL");
  if (!model || !*model)
    GTEST_SKIP() << "Set CONTAINER_TEST_GEMINI_MODEL to the configured remote model.";
  ASSERT_TRUE(assistant::assistantHttpAvailable()) << "The assistant HTTP transport is unavailable in this build.";
  auto settings = geminiSettings();
  settings.model = model;
  settings.timeout = 45s;
  const auto parsed = assistant::parseGpuTimingReceipt(recordedReceipt());
  ASSERT_TRUE(parsed);
  const auto response = assistant::requestAnswer(settings, *parsed);
  ASSERT_EQ(response.status, assistant::Status::Complete)
      << "The opted-in Gemini request did not complete. Check the user credential, model and quota.";
  EXPECT_FALSE(response.message.empty());
}

} // namespace
