#include "Container/utility/A2uiGpuTiming.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::ui::a2ui {
namespace {

using Json = nlohmann::json;
constexpr std::size_t kPassesPerPage = 32; // A2UI Select choice limit.

std::string fieldText(const Json& value, std::string_view key) {
  const auto field = value.find(key);
  if (field == value.end() || !field->is_string()) return {};
  const auto& text = field->get_ref<const std::string&>();
  return text.size() <= 1024 && text.find('\0') == std::string::npos ? text : std::string{};
}

std::optional<std::uint32_t> fieldCount(const Json& value, std::string_view key) {
  const auto field = value.find(key);
  if (field == value.end() || !field->is_number_integer()) return std::nullopt;
  if (!field->is_number_unsigned() && field->get<std::int64_t>() < 0) return std::nullopt;
  const auto count = field->get<std::uint64_t>();
  if (count > (std::numeric_limits<std::uint32_t>::max)()) return std::nullopt;
  return static_cast<std::uint32_t>(count);
}

std::optional<double> milliseconds(const Json& value, std::string_view key) {
  const auto field = value.find(key);
  if (field == value.end() || !field->is_number()) return std::nullopt;
  const auto ms = field->get<double>();
  return std::isfinite(ms) && ms >= 0.0 ? std::optional{ms} : std::nullopt;
}

Json getContext(const Json& receipt) {
  const auto context = receipt.find("context");
  if (context == receipt.end() || !context->is_object()) return nullptr;
  Json result = Json::object();
  for (const auto* key : {"technique", "model", "auxiliaryModel"}) result[key] = fieldText(*context, key);
  for (const auto* key : {"width", "height", "msaa"}) {
    if (const auto count = fieldCount(*context, key)) result[key] = *count;
  }
  for (const auto* key : {"geometryRevision", "auxiliaryGeometryRevision", "epoch"}) {
    const auto value = context->find(key);
    if (value != context->end() &&
        (value->is_number_unsigned() || (value->is_number_integer() && value->get<std::int64_t>() >= 0)))
      result[key] = value->get<std::uint64_t>();
  }
  return result;
}

std::string contextText(const Json& context) {
  if (context.is_null()) return "Renderer context unavailable";
  std::string result;
  const auto add = [&](std::string_view value) {
    if (value.empty()) return;
    if (!result.empty()) result += " | ";
    result += value;
  };
  add(fieldText(context, "technique"));
  const auto model = fieldText(context, "model");
  const auto auxiliary = fieldText(context, "auxiliaryModel");
  if (model.empty() && auxiliary.empty()) add("No model");
  add(model);
  add(auxiliary);
  const auto width = fieldCount(context, "width");
  const auto height = fieldCount(context, "height");
  if (width && height && *width && *height) add(std::to_string(*width) + " × " + std::to_string(*height));
  if (const auto msaa = fieldCount(context, "msaa"); msaa && *msaa) add(std::to_string(*msaa) + "× MSAA");
  return result;
}

std::string_view statusText(std::string_view status) {
  if (status == "ready") return "Ready";
  if (status == "running") return "Running";
  if (status == "complete") return "Complete";
  if (status == "cancelled") return "Cancelled";
  if (status == "timedOut") return "Timed out";
  return "Unavailable";
}

Json binding(std::string_view key) {
  return {{"@path", "/local/" + std::string(key)}};
}

Json value(std::string_view id, std::string_view label, std::string_view unit = {}) {
  Json component{{"id", id}, {"component", "Value"}, {"label", label}, {"value", binding(id)}};
  if (!unit.empty()) component["unit"] = unit;
  return component;
}

Json text(std::string_view id) {
  return {{"id", id}, {"component", "Text"}, {"text", binding(id)}};
}

} // namespace

GpuTimingSurface::GpuTimingSurface() {
  const auto session = surfaces_.beginSession();
  if (!surfaces_.apply(session, {{"version", "1.0"}, {"createSurface", {
         {"surfaceId", kGpuTimingSurfaceId}, {"catalogId", kCatalogId}}}})) {
    throw std::logic_error(surfaces_.lastError());
  }
  publish();
}

const Json& GpuTimingSurface::currentModel() const {
  return surfaces_.surfaces().begin()->second.dataModel.at("local");
}

std::string GpuTimingSurface::selectedTimer() const {
  return fieldText(currentModel(), "timer");
}

void GpuTimingSurface::clearMeasurement() {
  measurement_ = nullptr;
  measurementId_.reset();
  running_ = false;
}

void GpuTimingSurface::setTimers(const Json& receipt) {
  auto context = getContext(receipt);
  auto source = fieldText(receipt, "source");
  std::vector<std::string> timers;
  const auto active = receipt.find("timers");
  if (active == receipt.end() || !active->is_array() || active->size() > 256) {
    setUnavailable("The renderer returned an invalid GPU timer list.");
    return;
  }
  if (source != "none" && !source.empty()) {
    for (const auto& timer : *active) {
      if (!timer.is_string()) continue;
      const auto& name = timer.get_ref<const std::string&>();
      if (!name.empty() && name.size() <= 256 && name.find('\0') == std::string::npos &&
          std::ranges::find(timers, name) == timers.end()) {
        timers.push_back(name);
      }
    }
  }
  if (timers == timers_ && context == context_ && source == source_) return;
  if (fieldText(measurement_, "status") == "complete" &&
      (context != context_ || source != source_ ||
       std::ranges::find(timers, fieldText(measurement_, "timer")) == timers.end())) {
    clearMeasurement();
  }
  unavailableReason_.clear();
  context_ = std::move(context);
  source_ = std::move(source);
  timers_ = std::move(timers);
  const auto match = std::ranges::find(timers_, selectedTimer_);
  if (match != timers_.end()) page_ = static_cast<std::size_t>(match - timers_.begin()) / kPassesPerPage;
  publish();
}

void GpuTimingSurface::setMeasurement(const Json& receipt) {
  const auto id = fieldCount(receipt, "id");
  const auto state = fieldText(receipt, "status");
  const auto timer = fieldText(receipt, "timer");
  const auto source = fieldText(receipt, "source");
  const auto count = fieldCount(receipt, "samples");
  const auto target = fieldCount(receipt, "requestedSamples");
  const auto timing = receipt.find("milliseconds");
  const auto minimum = timing == receipt.end() ? std::nullopt : milliseconds(*timing, "min");
  const auto median = timing == receipt.end() ? std::nullopt : milliseconds(*timing, "median");
  const auto maximum = timing == receipt.end() ? std::nullopt : milliseconds(*timing, "max");
  const auto context = getContext(receipt);
  const bool validStats = count && target && *count && *count == *target && minimum && median &&
                          maximum && *minimum <= *median && *median <= *maximum;
  if (!id || !*id || timer.empty() || source.empty() || (running_ && id != measurementId_) ||
      (state != "running" && state != "cancelled" && state != "timedOut" &&
       (state != "complete" || !validStats || context.is_null() || source == "none"))) {
    setUnavailable("The renderer returned an invalid GPU measurement receipt.");
    return;
  }

  Json result{{"id", *id}, {"status", state}, {"source", source}, {"timer", timer}, {"context", context},
              {"reason", fieldText(receipt, "reason")}};
  if (count) result["samples"] = *count;
  if (target) result["requestedSamples"] = *target;
  if (state == "complete") {
    result["medianMs"] = *median;
    result["minMs"] = *minimum;
    result["maxMs"] = *maximum;
  }
  unavailableReason_.clear();
  measurementId_ = id;
  running_ = state == "running";
  measurement_ = std::move(result);
  publish();
}

void GpuTimingSurface::setUnavailable(std::string_view reason) {
  clearMeasurement();
  unavailableReason_ = reason.substr(0, 1024);
  if (unavailableReason_.empty() || unavailableReason_.find('\0') != std::string::npos)
    unavailableReason_ = "GPU timing unavailable.";
  publish();
}

void GpuTimingSurface::syncSelection() {
  if (running_ || timers_.empty()) return;
  const auto chosenPage = fieldText(currentModel(), "timerPage");
  const auto count = (timers_.size() + kPassesPerPage - 1) / kPassesPerPage;
  const auto previousPage = page_;
  for (std::size_t page = 0; page < count; ++page) {
    if (std::to_string(page) == chosenPage) {
      page_ = page;
      break;
    }
  }
  const auto chosenTimer = selectedTimer();
  if (chosenTimer != selectedTimer_ || page_ != previousPage) {
    clearMeasurement();
    unavailableReason_.clear();
    selectedTimer_ = chosenTimer;
    publish();
  }
}

void GpuTimingSurface::publish() {
  const auto pageCount = (timers_.size() + kPassesPerPage - 1) / kPassesPerPage;
  if (page_ >= pageCount) page_ = 0;
  const auto origin = timers_.begin() + page_ * kPassesPerPage;
  const auto end = origin + (std::min)(kPassesPerPage, static_cast<std::size_t>(timers_.end() - origin));
  if (std::find(origin, end, selectedTimer_) == end)
    selectedTimer_ = origin == end ? std::string{} : *origin;

  const auto state = !unavailableReason_.empty() ? "unavailable" :
      (measurement_.is_null() ? (timers_.empty() ? "unavailable" : "ready") : fieldText(measurement_, "status"));
  const auto reason = !unavailableReason_.empty() ? unavailableReason_ :
      (measurement_.is_null() && timers_.empty() ? "No GPU pass timers are available from the current renderer."
                                                : fieldText(measurement_, "reason"));
  const auto& context = measurement_.is_null() ? context_ : measurement_.at("context");
  const auto source = measurement_.is_null() ? source_ : fieldText(measurement_, "source");
  const auto count = fieldCount(measurement_, "samples");
  const auto target = fieldCount(measurement_, "requestedSamples");
  const auto progress = count ? (target ? std::to_string(*count) + " / " + std::to_string(*target)
                                        : std::to_string(*count)) : std::string{};
  Json model{{"timer", selectedTimer_}, {"timerPage", std::to_string(page_)}, {"status", state},
             {"statusText", statusText(state)}, {"reason", reason}, {"context", context},
             {"contextText", contextText(context)},
             {"source", source},
             {"measuredPass", fieldText(measurement_, "timer")}, {"sampleProgress", progress},
             {"sampleCount", count ? Json(*count) : Json(nullptr)},
             {"requestedSamples", target ? Json(*target) : Json(nullptr)}};
  for (const auto* key : {"medianMs", "minMs", "maxMs"}) {
    const auto stat = measurement_.find(key);
    model[key] = stat == measurement_.end() ? Json(nullptr) : *stat;
  }

  auto components = Json::array({text("statusText"), text("contextText")});
  auto children = Json::array({"statusText", "contextText"});
  const auto add = [&](Json component) {
    children.push_back(component.at("id"));
    components.push_back(std::move(component));
  };
  if (!source.empty() && source != "none") add(value("source", "Timing source"));
  if (!reason.empty()) add(text("reason"));
  if (!selectedTimer_.empty() && !running_) {
    if (pageCount > 1) {
      auto pages = Json::array();
      for (std::size_t page = 0; page < pageCount; ++page) {
        pages.push_back({{"label", std::to_string(page + 1) + " of " + std::to_string(pageCount)},
                         {"value", std::to_string(page)}});
      }
      add({{"id", "timerPage"}, {"component", "Select"}, {"label", "Pass list"},
           {"value", binding("timerPage")}, {"options", std::move(pages)}});
    }
    auto options = Json::array();
    for (auto timer = origin; timer != end; ++timer) options.push_back({{"label", *timer}, {"value", *timer}});
    add({{"id", "timer"}, {"component", "Select"}, {"label", "GPU pass"},
         {"value", binding("timer")}, {"options", std::move(options)}});
    add({{"id", "refresh"}, {"component", "Button"}, {"label", "Measure GPU pass"},
         {"action", {{"functionCall", {{"@call", "refreshGpuTimings"}}}}}});
  }
  if (!measurement_.is_null()) add(value("measuredPass", "Measurement pass"));
  if (!progress.empty()) add(value("sampleProgress", "Samples"));
  if (state == "complete") {
    components.push_back(value("medianMs", "Median", "ms"));
    components.push_back(value("minMs", "Minimum", "ms"));
    components.push_back(value("maxMs", "Maximum", "ms"));
    add({{"id", "timingStats"}, {"component", "Row"}, {"children", {"medianMs", "minMs", "maxMs"}}});
  }
  components.push_back({{"id", "root"}, {"component", "Column"}, {"children", std::move(children)}});
  const auto session = generation();
  if (!surfaces_.apply(session, {{"version", "1.0"}, {"updateDataModel", {
            {"surfaceId", kGpuTimingSurfaceId}, {"path", "/local"}, {"value", std::move(model)}}}}) ||
      !surfaces_.apply(session, {{"version", "1.0"}, {"updateComponents", {
            {"surfaceId", kGpuTimingSurfaceId}, {"components", std::move(components)}}}})) {
    throw std::logic_error(surfaces_.lastError());
  }
}

} // namespace container::ui::a2ui
