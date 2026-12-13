#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace container::launch {

enum class Technique { DeferredRaster, ForwardRaster, RayTracing, PathTracing, GaussianSplatting, RadianceField };
inline constexpr std::array<std::string_view, 6> techniques{
    "deferred-raster", "forward-raster", "ray-tracing",
    "path-tracing", "gaussian-splatting", "radiance-field"};
inline constexpr std::array<std::string_view, 4> forwardAliases{
    "forward-rendering", "real-time-rendering",
    "realtime-rendering", "real-time"};

[[nodiscard]] constexpr std::string_view techniqueName(Technique technique) {
  return techniques.at(static_cast<std::size_t>(technique));
}

[[nodiscard]] constexpr std::optional<Technique> findTechnique(std::string_view name) {
  if (std::ranges::find(forwardAliases, name) != forwardAliases.end()) return Technique::ForwardRaster;
  auto it = std::ranges::find(techniques, name);
  if (it == techniques.end()) return std::nullopt;
  return static_cast<Technique>(it - techniques.begin());
}

// Absent fields keep the host's defaults. An explicit empty model suppresses
// the desktop's sample model, including in packaged dataset review launches.
struct Request {
  std::optional<std::string> model, bimModel, reviewProject, saveReviewProject, recoveryDirectory;
  std::optional<float> importScale, bimImportScale;
  std::optional<uint32_t> scene;
  std::optional<int32_t> variant;
  std::optional<Technique> technique;
  std::optional<uint32_t> width, height, msaa, framesInFlight, warmupFrames, captureFrame;
  std::optional<float> fixedDt;
  std::optional<bool> taa, validation;
  std::optional<std::string> screenshot, captureSequence;
  std::optional<std::string> sensorCamera, sensorOutput, sensorLabels, sensorPose, writeSensorLabels;
  bool trustedMetadata{}, hidden{}, noUi{}, borderless{}, viewport{}, screenshotOffscreen{};
  bool sensorHeadless{}, sensorNormals{};

  bool operator==(const Request&) const = default;
};

enum class ErrorKind { Unknown, Missing, Invalid, Conflict };

struct Error : std::invalid_argument {
  Error(ErrorKind kind, std::string_view option, const std::string& detail);
  ErrorKind kind;
  std::string option;
};

// argv includes the program name. A feature handler may consume its own
// values by advancing the index to the last argument it handled.
using FeatureHandler = std::function<bool(std::string_view, int&)>;
[[nodiscard]] Request parse(int argc, const char* const argv[], const FeatureHandler& feature = {});
// Source selection is lexical. Host defaults and specialized sources are supplied
// after dispatch, before any project, model, or sensor sidecar is opened.
struct Sources {
  std::string primary, auxiliary;
  bool promoted{};
  bool gltfCapture{};
};
[[nodiscard]] Sources resolveSources(const Request& request, std::string_view defaultModel,
                                     std::size_t volumeSources = 0, bool hasPoseSource = false);
[[nodiscard]] std::vector<std::string> arguments(const Request& request);
[[nodiscard]] bool auxiliaryModel(std::string_view path);
[[nodiscard]] std::string help();
[[nodiscard]] std::string description();

}  // namespace container::launch
