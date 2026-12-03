#include "Container/renderer/core/RenderGraph.h"
#include "Container/renderer/core/RendererGpuMeasurementService.h"
#include "Container/renderer/core/RendererTelemetry.h"
#include "Container/utility/A2uiGpuTiming.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace a2ui = container::ui::a2ui;
using container::renderer::RendererGpuMeasurementService;
using container::renderer::RendererPassGpuTiming;
using container::renderer::RenderPassId;
using Json = nlohmann::json;
using namespace std::chrono_literals;

const Json kNoArguments = Json::object();
constexpr auto kNow = RendererGpuMeasurementService::Clock::time_point{};
constexpr char kSource[] = "timestamp queries";
constexpr std::string_view kList = "renderer_list_gpu_timers";
constexpr std::string_view kStart = "renderer_start_gpu_measurement";
constexpr std::string_view kPoll = "renderer_poll_gpu_measurement";
constexpr std::string_view kCancel = "renderer_cancel_gpu_measurement";

RendererGpuMeasurementService::Context context() {
  return {"deferred-raster", "fixture.gltf", "services.ifc", 640, 480, 4, 17, 18};
}

Json contextJson(const RendererGpuMeasurementService::Context& settings, uint64_t epoch) {
  return {{"technique", settings.technique}, {"model", settings.model},
          {"auxiliaryModel", settings.auxiliaryModel}, {"width", settings.width},
          {"height", settings.height}, {"msaa", settings.msaa},
          {"geometryRevision", settings.geometryRevision},
          {"auxiliaryGeometryRevision", settings.auxiliaryGeometryRevision}, {"epoch", epoch}};
}

void observe(RendererGpuMeasurementService& service, uint64_t epoch, uint64_t serial,
             float milliseconds, std::string_view source = kSource) {
  const std::array timings{RendererPassGpuTiming{RenderPassId::Lighting, milliseconds}};
  service.observe(epoch, serial, source, timings, kNow);
}

void expectNoStatistics(const Json& receipt) {
  EXPECT_FALSE(receipt.contains("milliseconds")) << receipt;
  EXPECT_FALSE(receipt.contains("firstRecordingSerial")) << receipt;
  EXPECT_FALSE(receipt.contains("lastRecordingSerial")) << receipt;
}

TEST(GpuTimingAssistant, SharedServiceIssuesBoundedReceiptsForRetiredFrames) {
  RendererGpuMeasurementService service;
  EXPECT_TRUE(RendererGpuMeasurementService::isTool(kList));
  EXPECT_TRUE(RendererGpuMeasurementService::isTool(kStart));
  EXPECT_TRUE(RendererGpuMeasurementService::isTool(kPoll));
  EXPECT_TRUE(RendererGpuMeasurementService::isTool(kCancel));
  EXPECT_FALSE(RendererGpuMeasurementService::isTool("renderer_get_status"));

  const auto empty = service.call(kList, kNoArguments, kNow);
  EXPECT_TRUE(empty.at("context").is_null());
  EXPECT_EQ(empty.at("timers"), Json::array());
  EXPECT_EQ(empty.at("source"), "none");
  EXPECT_EQ(empty.at("recordingSerial"), 0u);

  const auto settings = context();
  const auto epoch = service.setContext(settings, kNow);
  ASSERT_GT(epoch, 0u);
  const auto expectedContext = contextJson(settings, epoch);
  EXPECT_THROW((void)service.call(kStart, {{"timer", "Lighting"}}, kNow), std::invalid_argument);
  observe(service, epoch, 100, 2.0f);
  const auto available = service.call(kList, kNoArguments, kNow);
  EXPECT_EQ(available.at("context"), expectedContext);
  EXPECT_EQ(available.at("timers"), Json::array({"Lighting"}));
  EXPECT_EQ(available.at("source"), kSource);
  EXPECT_EQ(available.at("recordingSerial"), 100u);
  EXPECT_THROW((void)service.call(kStart, {{"timer", "Lighting"}, {"samples", 241}}, kNow),
               std::invalid_argument);

  const auto started = service.call(kStart, {{"timer", "Lighting"}, {"warmupFrames", 1},
                                             {"samples", 4}, {"timeoutMs", 1000}}, kNow);
  EXPECT_TRUE(service.running(kNow));
  EXPECT_EQ(started.at("context"), expectedContext);
  EXPECT_EQ(started.at("timer"), "Lighting");
  EXPECT_EQ(started.at("source"), kSource);
  EXPECT_EQ(started.at("status"), "running");
  expectNoStatistics(started);
  const Json query{{"id", started.at("id")}};
  EXPECT_EQ(service.setContext(settings, kNow), epoch);

  observe(service, epoch, 100, 900.0f);
  observe(service, epoch, 101, 800.0f);
  observe(service, epoch, 101, 700.0f);
  observe(service, epoch, 102, 1.0f);
  const auto pending = service.call(kPoll, query, kNow);
  EXPECT_EQ(pending.at("context"), expectedContext);
  EXPECT_EQ(pending.at("status"), "running");
  EXPECT_EQ(pending.at("warmupRemaining"), 0u);
  EXPECT_EQ(pending.at("samples"), 1u);
  EXPECT_EQ(pending.at("requestedSamples"), 4u);
  expectNoStatistics(pending);

  observe(service, epoch, 103, 3.0f);
  observe(service, epoch, 102, 600.0f);
  observe(service, epoch, 104, 5.0f);
  observe(service, epoch, 105, 7.0f);
  observe(service, epoch, 106, 500.0f);
  const auto finished = service.call(kPoll, query, kNow + 2s);
  EXPECT_FALSE(service.running(kNow));
  EXPECT_EQ(finished.at("status"), "complete");
  EXPECT_EQ(finished.at("context"), expectedContext);
  EXPECT_EQ(finished.at("timer"), "Lighting");
  EXPECT_EQ(finished.at("source"), kSource);
  EXPECT_EQ(finished.at("samples"), 4u);
  EXPECT_EQ(finished.at("requestedSamples"), 4u);
  EXPECT_EQ(finished.at("firstRecordingSerial"), 102u);
  EXPECT_EQ(finished.at("lastRecordingSerial"), 105u);
  EXPECT_EQ(finished.at("milliseconds"), (Json{{"mean", 4.0}, {"median", 4.0}, {"min", 1.0},
                                             {"max", 7.0}, {"stddev", std::sqrt(5.0)}}));
}

TEST(GpuTimingAssistant, ContextEpochPreventsLateRecordingsFromPollutingTheNextScene) {
  RendererGpuMeasurementService service;
  auto settings = context();
  const auto firstEpoch = service.setContext(settings, kNow);
  const auto originalContext = contextJson(settings, firstEpoch);
  observe(service, firstEpoch, 10, 4.0f);
  const Json originalArgs{{"timer", "Lighting"}, {"warmupFrames", 0}, {"samples", 2}};
  const auto started = service.call(kStart, originalArgs, kNow);
  const Json originalQuery{{"id", started.at("id")}};
  observe(service, firstEpoch, 11, 5.0f);

  settings.model = "replacement.gltf";
  ++settings.geometryRevision;
  const auto nextEpoch = service.setContext(settings, kNow);
  ASSERT_GT(nextEpoch, firstEpoch);
  const auto newContext = contextJson(settings, nextEpoch);
  const auto invalidated = service.call(kPoll, originalQuery, kNow);
  EXPECT_EQ(invalidated.at("context"), originalContext);
  EXPECT_EQ(invalidated.at("status"), "cancelled");
  EXPECT_EQ(invalidated.at("reason"), "The renderer measurement context changed");
  EXPECT_EQ(invalidated.at("samples"), 1u);
  expectNoStatistics(invalidated);

  // These retired frames arrived after the scene switch. A high stale
  // serial must neither advertise a timer nor poison the new serial watermark.
  observe(service, firstEpoch, 900, 600.0f);
  auto timers = service.call(kList, kNoArguments, kNow);
  EXPECT_EQ(timers.at("context"), newContext);
  EXPECT_EQ(timers.at("recordingSerial"), 0u);
  EXPECT_EQ(timers.at("source"), "none");
  EXPECT_EQ(timers.at("timers"), Json::array());
  EXPECT_THROW((void)service.call(kStart, originalArgs, kNow), std::invalid_argument);

  observe(service, nextEpoch, 12, 4.0f);
  timers = service.call(kList, kNoArguments, kNow);
  EXPECT_EQ(timers.at("recordingSerial"), 12u);
  const auto restarted = service.call(kStart, originalArgs, kNow);
  const Json nextQuery{{"id", restarted.at("id")}};
  EXPECT_NE(restarted.at("id"), started.at("id"));
  EXPECT_THROW((void)service.call(kPoll, originalQuery, kNow), std::invalid_argument);
  observe(service, firstEpoch, 901, 700.0f);
  const auto fresh = service.call(kPoll, nextQuery, kNow);
  EXPECT_EQ(fresh.at("status"), "running");
  EXPECT_EQ(fresh.at("samples"), 0u);
  expectNoStatistics(fresh);
  observe(service, nextEpoch, 13, 6.0f);
  observe(service, nextEpoch, 14, 8.0f);
  const auto complete = service.call(kPoll, nextQuery, kNow);
  EXPECT_EQ(complete.at("context"), newContext);
  EXPECT_EQ(complete.at("firstRecordingSerial"), 13u);
  EXPECT_EQ(complete.at("lastRecordingSerial"), 14u);
  EXPECT_EQ(complete.at("milliseconds").at("median"), 7.0);
}

TEST(GpuTimingAssistant, EachTechniqueAndGeometryContextChangeInvalidatesTheActiveRun) {
  const auto baseline = context();
  auto technique = baseline, primaryGeometry = baseline, auxiliaryGeometry = baseline;
  technique.technique = "forward-raster";
  ++primaryGeometry.geometryRevision;
  ++auxiliaryGeometry.auxiliaryGeometryRevision;
  for (const auto& changed : {technique, primaryGeometry, auxiliaryGeometry}) {
    RendererGpuMeasurementService service;
    const auto epoch = service.setContext(baseline, kNow);
    observe(service, epoch, 70, 1.0f);
    const auto started = service.call(kStart, {{"timer", "Lighting"}}, kNow);
    EXPECT_GT(service.setContext(changed, kNow), epoch);
    const auto cancelled = service.call(kPoll, {{"id", started.at("id")}}, kNow);
    EXPECT_EQ(cancelled.at("status"), "cancelled");
    EXPECT_EQ(cancelled.at("reason"), "The renderer measurement context changed");
    EXPECT_EQ(cancelled.at("context"), contextJson(baseline, epoch));
    expectNoStatistics(cancelled);
  }
}

TEST(GpuTimingAssistant, CancelTimeoutAndTimingSourceChangeDoNotInventStatistics) {
  RendererGpuMeasurementService service;
  const auto settings = context();
  const auto epoch = service.setContext(settings, kNow);
  const Json arguments{{"timer", "Lighting"}, {"warmupFrames", 0}, {"samples", 2}, {"timeoutMs", 100}};
  observe(service, epoch, 20, 2.0f);

  const auto started = service.call(kStart, arguments, kNow);
  const Json cancelQuery{{"id", started.at("id")}};
  observe(service, epoch, 21, 3.0f);
  const auto cancelled = service.call(kCancel, cancelQuery, kNow);
  EXPECT_EQ(cancelled.at("status"), "cancelled");
  EXPECT_EQ(cancelled.at("samples"), 1u);
  EXPECT_EQ(cancelled.at("context"), contextJson(settings, epoch));
  expectNoStatistics(cancelled);
  observe(service, epoch, 22, 6.0f);
  EXPECT_EQ(service.call(kPoll, cancelQuery, kNow), cancelled);

  const auto timeout = service.call(kStart, arguments, kNow);
  const auto expired = service.call(kPoll, {{"id", timeout.at("id")}}, kNow + 100ms);
  EXPECT_EQ(expired.at("status"), "timedOut");
  EXPECT_EQ(expired.at("samples"), 0u);
  EXPECT_FALSE(expired.at("reason").get<std::string>().empty());
  expectNoStatistics(expired);

  const auto changed = service.call(kStart, arguments, kNow + 100ms);
  const std::array readings{RendererPassGpuTiming{RenderPassId::Lighting, 12.0f}};
  service.observe(epoch, 23, "VK_KHR_performance_query", readings, kNow + 100ms);
  const auto interrupted = service.call(kPoll, {{"id", changed.at("id")}}, kNow + 100ms);
  EXPECT_EQ(interrupted.at("status"), "cancelled");
  EXPECT_EQ(interrupted.at("reason"), "The GPU timing source changed");
  EXPECT_EQ(interrupted.at("source"), kSource);
  EXPECT_EQ(interrupted.at("samples"), 0u);
  expectNoStatistics(interrupted);
}

const a2ui::Surface& timingSurface(const a2ui::GpuTimingSurface& adapter) {
  return adapter.surfaces().surfaces().at(std::string(a2ui::kGpuTimingSurfaceId));
}

void expectDisplayed(const a2ui::GpuTimingSurface& adapter, const std::string& id,
                     a2ui::ComponentType type, const Json& value,
                     std::string_view label = {}, std::string_view unit = {}) {
  const auto& surface = timingSurface(adapter);
  const auto& children = surface.components.at("root").children;
  ASSERT_NE(std::ranges::find(children, id), children.end()) << id;
  const auto& component = surface.components.at(id);
  EXPECT_EQ(component.type, type) << id;
  EXPECT_EQ(component.label, label) << id;
  EXPECT_EQ(component.unit.value_or(""), unit) << id;
  const auto* resolved = adapter.surfaces().resolve(surface, component.value);
  ASSERT_NE(resolved, nullptr) << id;
  EXPECT_EQ(*resolved, value) << id;
}

void expectProjectionStatsHidden(const a2ui::GpuTimingSurface& adapter) {
  const auto& surface = timingSurface(adapter);
  const auto& children = surface.components.at("root").children;
  EXPECT_EQ(std::ranges::find(children, "timingStats"), children.end());
  for (const auto* key : {"medianMs", "minMs", "maxMs"}) {
    EXPECT_TRUE(surface.dataModel.at("local").at(key).is_null()) << key;
  }
}

TEST(GpuTimingAssistant, NativeA2uiValuesAndUnitsMatchTheSharedReceipt) {
  RendererGpuMeasurementService service;
  a2ui::GpuTimingSurface adapter;
  const auto session = adapter.generation();
  const auto surfaceGeneration = timingSurface(adapter).generation;
  const auto settings = context();
  const auto epoch = service.setContext(settings, kNow);
  const auto expectedContext = contextJson(settings, epoch);
  const std::string displayContext = "deferred-raster | fixture.gltf | services.ifc | 640 \xC3\x97 480 | 4\xC3\x97 MSAA";

  adapter.setTimers(service.call(kList, kNoArguments, kNow));
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Unavailable");
  expectDisplayed(adapter, "reason", a2ui::ComponentType::Text,
                  "No GPU pass timers are available from the current renderer.");
  EXPECT_TRUE(adapter.selectedTimer().empty());
  EXPECT_FALSE(adapter.measurementId().has_value());
  expectProjectionStatsHidden(adapter);

  const std::array readings{RendererPassGpuTiming{RenderPassId::GBuffer, 4.0f},
                            RendererPassGpuTiming{RenderPassId::Lighting, 3.0f}};
  service.observe(epoch, 40, kSource, readings, kNow);
  adapter.setTimers(service.call(kList, kNoArguments, kNow));
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Ready");
  expectDisplayed(adapter, "contextText", a2ui::ComponentType::Text, displayContext);
  expectDisplayed(adapter, "source", a2ui::ComponentType::Value, kSource, "Timing source");
  expectDisplayed(adapter, "timer", a2ui::ComponentType::Select, "GBuffer", "GPU pass");
  const auto& choices = timingSurface(adapter).components.at("timer").options;
  ASSERT_EQ(choices.size(), 2u);
  EXPECT_EQ(choices[0].label, "GBuffer");
  EXPECT_EQ(choices[0].value, "GBuffer");
  EXPECT_EQ(choices[1].label, "Lighting");
  EXPECT_EQ(choices[1].value, "Lighting");
  const auto& button = timingSurface(adapter).components.at("refresh");
  EXPECT_EQ(button.type, a2ui::ComponentType::Button);
  EXPECT_EQ(button.label, "Measure GPU pass");
  EXPECT_EQ(adapter.surfaces().activate(session, a2ui::kGpuTimingSurfaceId, "refresh"),
            a2ui::Action::RefreshGpuTimings);
  ASSERT_TRUE(adapter.surfaces().setSelection(session, a2ui::kGpuTimingSurfaceId, "timer", "Lighting"));
  adapter.syncSelection();
  EXPECT_EQ(adapter.selectedTimer(), "Lighting");

  const auto started = service.call(kStart, {{"timer", adapter.selectedTimer()},
                                             {"warmupFrames", 0}, {"samples", 4}}, kNow);
  adapter.setMeasurement(started);
  EXPECT_TRUE(adapter.running());
  EXPECT_EQ(adapter.measurementId(), started.at("id").get<uint32_t>());
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Running");
  expectDisplayed(adapter, "contextText", a2ui::ComponentType::Text, displayContext);
  expectDisplayed(adapter, "source", a2ui::ComponentType::Value, started.at("source"), "Timing source");
  expectDisplayed(adapter, "measuredPass", a2ui::ComponentType::Value, "Lighting", "Measurement pass");
  expectDisplayed(adapter, "sampleProgress", a2ui::ComponentType::Value, "0 / 4", "Samples");
  expectProjectionStatsHidden(adapter);

  const Json query{{"id", started.at("id")}};
  observe(service, epoch, 41, 2.0f);
  adapter.setMeasurement(service.call(kPoll, query, kNow));
  expectDisplayed(adapter, "sampleProgress", a2ui::ComponentType::Value, "1 / 4", "Samples");
  expectProjectionStatsHidden(adapter);
  observe(service, epoch, 42, 4.0f);
  observe(service, epoch, 43, 8.0f);
  observe(service, epoch, 44, 10.0f);
  const auto finished = service.call(kPoll, query, kNow);
  adapter.setMeasurement(finished);
  EXPECT_FALSE(adapter.running());
  EXPECT_EQ(adapter.generation(), session);
  EXPECT_EQ(timingSurface(adapter).generation, surfaceGeneration);
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Complete");
  expectDisplayed(adapter, "contextText", a2ui::ComponentType::Text, displayContext);
  expectDisplayed(adapter, "timer", a2ui::ComponentType::Select, "Lighting", "GPU pass");
  expectDisplayed(adapter, "source", a2ui::ComponentType::Value, finished.at("source"), "Timing source");
  expectDisplayed(adapter, "measuredPass", a2ui::ComponentType::Value, finished.at("timer"), "Measurement pass");
  expectDisplayed(adapter, "sampleProgress", a2ui::ComponentType::Value, "4 / 4", "Samples");
  const auto& surface = timingSurface(adapter);
  const auto& model = surface.dataModel.at("local");
  EXPECT_EQ(model.at("context"), expectedContext);
  EXPECT_EQ(model.at("source"), finished.at("source"));
  EXPECT_EQ(model.at("sampleCount"), finished.at("samples"));
  EXPECT_EQ(model.at("requestedSamples"), finished.at("requestedSamples"));
  ASSERT_EQ(surface.components.at("timingStats").children,
            (std::vector<std::string>{"medianMs", "minMs", "maxMs"}));
  const auto& stats = finished.at("milliseconds");
  const auto checkTiming = [&](const char* id, const char* label, const char* key) {
    const auto& component = surface.components.at(id);
    EXPECT_EQ(component.type, a2ui::ComponentType::Value) << id;
    EXPECT_EQ(component.label, label) << id;
    EXPECT_EQ(component.unit.value_or(""), "ms") << id;
    const auto* resolved = adapter.surfaces().resolve(surface, component.value);
    ASSERT_NE(resolved, nullptr) << id;
    EXPECT_EQ(*resolved, stats.at(key)) << id;
  };
  checkTiming("medianMs", "Median", "median");
  checkTiming("minMs", "Minimum", "min");
  checkTiming("maxMs", "Maximum", "max");
  EXPECT_EQ(stats.at("median"), 6.0);
  EXPECT_EQ(stats.at("min"), 2.0);
  EXPECT_EQ(stats.at("max"), 10.0);
}

TEST(GpuTimingAssistant, ProjectionQualifiesCancellationAndRejectsAnInvalidCompleteReceipt) {
  RendererGpuMeasurementService service;
  a2ui::GpuTimingSurface adapter;
  auto settings = context();
  const auto epoch = service.setContext(settings, kNow);
  observe(service, epoch, 51, 2.0f);
  adapter.setTimers(service.call(kList, kNoArguments, kNow));
  const Json arguments{{"timer", "Lighting"}, {"warmupFrames", 0}, {"samples", 2}};
  auto pending = service.call(kStart, arguments, kNow);
  const Json query{{"id", pending.at("id")}};
  pending["milliseconds"] = {{"median", 777}, {"min", 777}, {"max", 777}};
  adapter.setMeasurement(pending);
  expectProjectionStatsHidden(adapter);

  settings.model = "replacement.gltf";
  ++settings.geometryRevision;
  const auto nextEpoch = service.setContext(settings, kNow);
  adapter.setTimers(service.call(kList, kNoArguments, kNow));
  const auto cancelled = service.call(kPoll, query, kNow);
  adapter.setMeasurement(cancelled);
  EXPECT_FALSE(adapter.running());
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Cancelled");
  expectDisplayed(adapter, "reason", a2ui::ComponentType::Text, cancelled.at("reason"));
  expectDisplayed(adapter, "source", a2ui::ComponentType::Value, cancelled.at("source"), "Timing source");
  expectDisplayed(adapter, "sampleProgress", a2ui::ComponentType::Value, "0 / 2", "Samples");
  EXPECT_EQ(timingSurface(adapter).dataModel.at("local").at("context"), cancelled.at("context"));
  EXPECT_EQ(cancelled.at("context").at("model"), "fixture.gltf");
  expectProjectionStatsHidden(adapter);

  observe(service, nextEpoch, 52, 4.0f);
  adapter.setTimers(service.call(kList, kNoArguments, kNow));
  const auto fresh = service.call(kStart, arguments, kNow);
  adapter.setMeasurement(fresh);
  adapter.setMeasurement(service.call(kPoll, {{"id", fresh.at("id")}}, kNow + 11s));
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Timed out");
  expectProjectionStatsHidden(adapter);

  auto bad = fresh;
  bad["status"] = "complete";
  bad["samples"] = 2;
  bad["milliseconds"] = {{"median", 123}, {"min", 999}, {"max", 100}};
  adapter.setMeasurement(bad);
  EXPECT_FALSE(adapter.running());
  EXPECT_FALSE(adapter.measurementId().has_value());
  expectDisplayed(adapter, "statusText", a2ui::ComponentType::Text, "Unavailable");
  expectDisplayed(adapter, "reason", a2ui::ComponentType::Text,
                  "The renderer returned an invalid GPU measurement receipt.");
  expectProjectionStatsHidden(adapter);

  adapter.setUnavailable("The selected GPU timer is unavailable.");
  expectDisplayed(adapter, "reason", a2ui::ComponentType::Text, "The selected GPU timer is unavailable.");
  expectProjectionStatsHidden(adapter);
}

} // namespace
