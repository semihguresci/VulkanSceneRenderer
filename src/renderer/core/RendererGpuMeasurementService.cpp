#include "Container/renderer/core/RendererGpuMeasurementService.h"

#include "Container/renderer/core/RenderGraph.h"
#include "Container/renderer/core/RendererTelemetry.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

using Json = nlohmann::json;
constexpr std::string_view kList = "renderer_list_gpu_timers";
constexpr std::string_view kStart = "renderer_start_gpu_measurement";
constexpr std::string_view kPoll = "renderer_poll_gpu_measurement";
constexpr std::string_view kCancel = "renderer_cancel_gpu_measurement";

Json contextJson(const RendererGpuMeasurementService::Context& context, uint64_t epoch) {
  return {{"technique", context.technique}, {"model", context.model}, {"auxiliaryModel", context.auxiliaryModel},
          {"width", context.width}, {"height", context.height}, {"msaa", context.msaa},
          {"geometryRevision", context.geometryRevision}, {"auxiliaryGeometryRevision", context.auxiliaryGeometryRevision},
          {"epoch", epoch}};
}

void checkArguments(const Json& arguments, std::initializer_list<std::string_view> allowed) {
  if (!arguments.is_object()) throw std::invalid_argument("Tool arguments must be an object");
  for (const auto& item : arguments.items()) {
    if (std::ranges::find(allowed, std::string_view(item.key())) == allowed.end())
      throw std::invalid_argument("Unknown tool argument: " + item.key());
  }
}

uint32_t integerArgument(const Json& arguments, std::string_view key, uint32_t minimum, uint32_t maximum,
                         std::optional<uint32_t> fallback = std::nullopt) {
  const auto item = arguments.find(key);
  if (item == arguments.end()) {
    if (fallback) return *fallback;
    throw std::invalid_argument("Missing tool argument: " + std::string(key));
  }
  if (!item->is_number_integer()) throw std::invalid_argument("Expected numeric tool argument: " + std::string(key));
  const auto number = item->get<double>();
  if (number < minimum || number > maximum)
    throw std::invalid_argument("Tool argument out of range: " + std::string(key));
  return static_cast<uint32_t>(number);
}

const std::string& timerArgument(const Json& arguments) {
  const auto item = arguments.find("timer");
  if (item == arguments.end()) throw std::invalid_argument("Missing tool argument: timer");
  if (!item->is_string()) throw std::invalid_argument("Invalid string tool argument: timer");
  const auto& timer = item->get_ref<const std::string&>();
  if (timer.empty() || timer.size() > 128 || timer.find('\0') != std::string::npos)
    throw std::invalid_argument("Invalid string tool argument: timer");
  return timer;
}

} // namespace

uint64_t RendererGpuMeasurementService::setContext(Context context, Clock::time_point now) {
  if (context_ && *context_ == context) return epoch_;
  if (epoch_ == std::numeric_limits<uint64_t>::max()) throw std::runtime_error("GPU timing context epochs exhausted");
  invalidate("The renderer measurement context changed", now);
  context_ = std::move(context);
  serialWatermark_ = 0;
  latestSerial_ = 0;
  timingSource_ = "none";
  timers_.clear();
  return ++epoch_;
}

void RendererGpuMeasurementService::observe(uint64_t contextEpoch, uint64_t serial, std::string_view source,
                                            std::span<const RendererPassGpuTiming> timings, Clock::time_point now) {
  if (!context_ || contextEpoch != epoch_ || (serial && serial <= serialWatermark_)) return;
  if (source.empty()) source = "none";
  if (source != timingSource_) {
    invalidate("The GPU timing source changed", now);
    timingSource_ = source;
  }
  timers_.clear();
  if (serial) serialWatermark_ = serial;
  latestSerial_ = source == "none" ? 0 : serial;
  if (!latestSerial_) return;

  std::optional<double> sample;
  for (const auto& timing : timings) {
    if (renderPassName(timing.id).empty() || !std::isfinite(timing.milliseconds) || timing.milliseconds < 0.0f)
      continue;
    if (std::ranges::find(timers_, timing.id) != timers_.end()) continue;
    timers_.push_back(timing.id);
    if (receipt_ && timing.id == receipt_->timer) sample = timing.milliseconds;
  }
  if (receipt_) receipt_->measurement.observe(serial, sample, now);
}

bool RendererGpuMeasurementService::isTool(std::string_view tool) {
  return tool == kList || tool == kStart || tool == kPoll || tool == kCancel;
}

bool RendererGpuMeasurementService::running(Clock::time_point now) const {
  return receipt_ && receipt_->measurement.status(now) == RendererMcpMeasurement::Status::Running;
}

void RendererGpuMeasurementService::invalidate(std::string_view reason, Clock::time_point now) {
  if (!running(now)) return;
  receipt_->measurement.cancel(now);
  receipt_->invalidationReason = reason;
}

Json RendererGpuMeasurementService::report(Clock::time_point now) const {
  const auto& receipt = *receipt_;
  auto result = receipt.measurement.report(now);
  result["id"] = receiptId_;
  result["timer"] = renderPassName(receipt.timer);
  result["source"] = receipt.source;
  result["context"] = contextJson(receipt.context, receipt.epoch);
  if (!receipt.invalidationReason.empty())
    result["reason"] = receipt.invalidationReason;
  else if (result.at("status") == "timedOut")
    result["reason"] = "The requested number of distinct GPU samples did not retire by the deadline";
  return result;
}

Json RendererGpuMeasurementService::call(std::string_view tool, const Json& arguments, Clock::time_point now) {
  if (tool == kList) {
    checkArguments(arguments, {});
    Json available = Json::array();
    for (const auto timer : timers_) available.push_back(renderPassName(timer));
    return {{"timers", std::move(available)}, {"source", timingSource_}, {"recordingSerial", latestSerial_},
            {"context", context_ ? contextJson(*context_, epoch_) : Json(nullptr)}};
  }
  if (tool == kStart) {
    checkArguments(arguments, {"timer", "warmupFrames", "samples", "timeoutMs"});
    if (running(now)) throw std::invalid_argument("A GPU measurement is already running");
    const auto& timer = timerArgument(arguments);
    const auto active = std::ranges::find_if(timers_, [&timer](auto id) { return renderPassName(id) == timer; });
    if (active == timers_.end())
      throw std::invalid_argument("GPU timer is unavailable in the last retired frame: " + timer);
    if (receiptId_ == std::numeric_limits<uint32_t>::max())
      throw std::runtime_error("GPU measurement IDs exhausted");
    const auto warmup = integerArgument(arguments, "warmupFrames", 0, 240, 8);
    const auto samples = integerArgument(arguments, "samples", 1, 240, 30);
    const auto timeout = integerArgument(arguments, "timeoutMs", 100, 30000, 10000);
    receipt_.emplace(Receipt{
        RendererMcpMeasurement(latestSerial_, warmup, samples, now + std::chrono::milliseconds(timeout)),
        *context_, epoch_, *active, timingSource_, {}});
    ++receiptId_;
    return report(now);
  }
  if (tool == kPoll || tool == kCancel) {
    checkArguments(arguments, {"id"});
    const auto id = integerArgument(arguments, "id", 1, std::numeric_limits<uint32_t>::max());
    if (!receipt_ || id != receiptId_) throw std::invalid_argument("Unknown GPU measurement ID");
    if (tool == kCancel) receipt_->measurement.cancel(now);
    return report(now);
  }
  throw std::invalid_argument("Unknown GPU measurement tool");
}

} // namespace container::renderer
