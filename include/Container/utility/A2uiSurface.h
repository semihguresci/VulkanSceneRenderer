#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace container::ui::a2ui {

inline constexpr std::string_view kCatalogId =
    "https://vulkanscenerenderer.dev/a2ui/catalogs/editor/v1/catalog.json";
// Used only for programmatically generated documents in the native light editor.
inline constexpr std::string_view kLocalLightEditCatalogId =
    "https://vulkanscenerenderer.dev/a2ui/catalogs/local-light-edit/v1/catalog.json";

enum class SurfaceProfile { Editor, LocalLightEdit };
enum class ComponentType { Text, Row, Column, Value, Select, Button, NumberInput };
enum class Action {
  RefreshGpuTimings,
  PreviewLightIntensity, ReviseLightIntensity, ApplyLightIntensity, RejectLightIntensity
};

struct Binding {
  nlohmann::json literal;
  std::optional<std::string> path;
};

struct Option {
  std::string label, value;
};

struct NumericRange {
  double minimum{}, maximum{};
};

struct Component {
  std::string id;
  ComponentType type{};
  std::string label;
  Binding value;
  std::vector<std::string> children;
  std::vector<Option> options;
  std::optional<std::string> unit, accessibilityDescription;
  std::optional<NumericRange> range;
  std::optional<Action> action;
  bool enabled{true};
};

struct Surface {
  std::string id;
  std::uint64_t generation{};
  std::map<std::string, Component, std::less<>> components;
  nlohmann::json dataModel = nlohmann::json::object();
};

// Transport owners retain the generation they received when beginning a session.
// Apply messages and handle user interactions on the same thread.
class SurfaceStore {
public:
  using Surfaces = std::map<std::string, Surface, std::less<>>;

  SurfaceStore() = default;
  explicit SurfaceStore(SurfaceProfile profile) : profile_(profile) {}

  [[nodiscard]] std::uint64_t beginSession();
  void cancelSession();
  [[nodiscard]] bool apply(std::uint64_t generation, const nlohmann::json& message);
  [[nodiscard]] bool setSelection(std::uint64_t generation, std::string_view surfaceId,
                                  std::string_view componentId, std::string_view value);
  [[nodiscard]] bool setNumberDraft(std::uint64_t generation, std::string_view surfaceId,
                                    std::string_view componentId, std::string_view value);
  [[nodiscard]] std::optional<Action> activate(std::uint64_t generation, std::string_view surfaceId,
                                               std::string_view componentId);
  void setGpuPassSumMs(std::optional<double> milliseconds);

  [[nodiscard]] const Surfaces& surfaces() const noexcept { return surfaces_; }
  [[nodiscard]] const std::string& lastError() const noexcept { return lastError_; }
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
  // The result is valid until the store or binding is modified. Unavailable
  // values resolve to nullptr, including when host telemetry has no sample.
  [[nodiscard]] const nlohmann::json* resolve(const Surface& surface, const Binding& binding) const;

private:
  [[nodiscard]] bool checkSession(std::uint64_t generation);
  [[nodiscard]] bool fail(std::string message);
  [[nodiscard]] bool setControlValue(Surface& surface, const Component& component, std::string_view value);

  SurfaceProfile profile_{SurfaceProfile::Editor};
  Surfaces surfaces_;
  std::string lastError_;
  nlohmann::json gpuPassSumMs_;
  std::uint64_t generation_{};
  std::uint64_t surfaceGeneration_{};
  bool active_{false};
};

} // namespace container::ui::a2ui
