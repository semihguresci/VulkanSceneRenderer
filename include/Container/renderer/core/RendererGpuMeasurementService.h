#pragma once

#include "Container/renderer/core/RendererMcpServer.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace container::renderer {

enum class RenderPassId : uint8_t;
struct RendererPassGpuTiming;

// Renderer-owner-thread service shared by the native UI and MCP. Recordings
// retain the context epoch from submission until their timings retire.
class RendererGpuMeasurementService {
 public:
  using Clock = RendererMcpMeasurement::Clock;

  struct Context {
    std::string technique, model, auxiliaryModel;
    uint32_t width{}, height{}, msaa{};
    uint64_t geometryRevision{}, auxiliaryGeometryRevision{};
    bool operator==(const Context&) const = default;
  };

  uint64_t setContext(Context context, Clock::time_point now = Clock::now());
  // A zero serial explicitly clears the published list of retired timers.
  void observe(uint64_t contextEpoch, uint64_t serial, std::string_view source,
               std::span<const RendererPassGpuTiming> timings, Clock::time_point now = Clock::now());

  [[nodiscard]] nlohmann::json call(std::string_view tool, const nlohmann::json& arguments,
                                    Clock::time_point now = Clock::now());
  [[nodiscard]] static bool isTool(std::string_view tool);
  [[nodiscard]] bool running(Clock::time_point now = Clock::now()) const;

 private:
  struct Receipt {
    RendererMcpMeasurement measurement;
    Context context;
    uint64_t epoch;
    RenderPassId timer;
    std::string source;
    std::string_view invalidationReason;
  };

  void invalidate(std::string_view reason, Clock::time_point now);
  [[nodiscard]] nlohmann::json report(Clock::time_point now) const;

  std::optional<Context> context_;
  uint64_t epoch_{}, serialWatermark_{}, latestSerial_{};
  std::string timingSource_{"none"};
  std::vector<RenderPassId> timers_;
  uint32_t receiptId_{};
  std::optional<Receipt> receipt_;
};

} // namespace container::renderer
