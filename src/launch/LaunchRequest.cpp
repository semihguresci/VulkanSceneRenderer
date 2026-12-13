#include "Container/launch/LaunchRequest.h"
#include "Container/utility/TemporalSettings.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <type_traits>
#include <variant>

namespace container::launch {
namespace {

template<class T> using Field = std::optional<T> Request::*;
using Binding = std::variant<bool Request::*, Field<bool>, Field<std::string>, Field<uint32_t>,
                             Field<int32_t>, Field<float>, Field<Technique>>;
constexpr uint32_t maxUint = std::numeric_limits<uint32_t>::max();
constexpr uint32_t maxIndex = std::numeric_limits<int32_t>::max();

struct Option {
  std::string_view name;
  Binding field;
  std::string_view help;
  std::string_view alias{};
  uint32_t minimum{};
  uint32_t maximum{maxUint};
  bool enabled{true};

  std::string_view type() const {
    if (std::holds_alternative<Field<std::string>>(field)) return "path";
    if (std::holds_alternative<Field<uint32_t>>(field)) return "uint";
    if (std::holds_alternative<Field<int32_t>>(field)) return "variant";
    if (std::holds_alternative<Field<float>>(field)) return "float";
    if (std::holds_alternative<Field<Technique>>(field)) return "technique";
    return "flag";
  }
  int arity() const { return type() == "flag" ? 0 : 1; }
  bool allowsEmpty() const {
    auto member = std::get_if<Field<std::string>>(&field);
    return member && *member == &Request::model;
  }
};

constexpr Option options[]{
    {"--model", &Request::model, "glTF or auxiliary BIM/IFC/USD/VDB model. An empty value clears the default"},
    {"--bim-model", &Request::bimModel, "Additional BIM/IFC/USD/VDB model"},
    {"--review-project", &Request::reviewProject, "Open a saved review project"},
    {"--trusted-metadata", &Request::trustedMetadata, "Allow large project, batch and camera metadata for this launch"},
    {"--save-review-project", &Request::saveReviewProject, "Save the initial review to a project file"},
    {"--review-recovery-dir", &Request::recoveryDirectory, "Override the local review recovery directory"},
    {"--import-scale", &Request::importScale, "Model import scale"},
    {"--bim-import-scale", &Request::bimImportScale, "Auxiliary model import scale"},
    {"--gltf-scene", &Request::scene, "Select a zero-based glTF scene", {}, 0, maxIndex},
    {"--gltf-variant", &Request::variant, "Select a zero-based material variant, -1 or default", {}, 0, maxIndex},
    {"--render-technique", &Request::technique, "Render technique"},
    {"--width", &Request::width, "Window width in pixels", {}, 1, maxIndex},
    {"--height", &Request::height, "Window height in pixels", {}, 1, maxIndex},
    {"--msaa", &Request::msaa, "Requested MSAA sample count"},
    {"--frames-in-flight", &Request::framesInFlight, "Graphics frame slots", {}, 1, 4},
    {"--taa", &Request::taa, "Enable temporal antialiasing"},
    {"--no-taa", &Request::taa, "Disable temporal antialiasing", {}, 0, maxUint, false},
    {"--screenshot", &Request::screenshot, "Capture window PNG or scene-linear EXR", "--visual-regression-capture"},
    {"--screenshot-viewport", &Request::viewport, "Omit editor overlays from PNG capture"},
    {"--screenshot-offscreen", &Request::screenshotOffscreen, "Capture PNG or EXR without creating a window"},
    {"--capture-sequence", &Request::captureSequence, "Capture a temporal sequence"},
    {"--warmup-frames", &Request::warmupFrames, "Capture warmup frames", {}, 0, maxUint - 2},
    {"--capture-frame", &Request::captureFrame, "Screenshot frame", {}, 0, maxUint - 1},
    {"--fixed-dt", &Request::fixedDt, "Capture timestep in seconds"},
    {"--sensor-camera", &Request::sensorCamera, "Capture a calibrated BIM or glTF camera dataset from JSON"},
    {"--sensor-headless", &Request::sensorHeadless, "Run sensor capture or glTF label export without a window or swapchain"},
    {"--sensor-output", &Request::sensorOutput, "Create a new output directory for the camera dataset"},
    {"--sensor-gltf-labels", &Request::sensorLabels, "Read the glTF sensor label sidecar"},
    {"--sensor-gltf-object-pose", &Request::sensorPose, "Apply fixed REP-103 world pose offsets to a glTF sensor scene"},
    {"--sensor-normals", &Request::sensorNormals, "Add REP-103 world shading normals to glTF sensor frames"},
    {"--write-sensor-gltf-labels", &Request::writeSensorLabels, "Write an editable label sidecar for the active glTF scene"},
    {"--validation", &Request::validation, "Enable Vulkan validation"},
    {"--no-validation", &Request::validation, "Disable Vulkan validation", {}, 0, maxUint, false},
    {"--hidden", &Request::hidden, "Hide the window"},
    {"--no-ui", &Request::noUi, "Disable GUI"},
    {"--borderless", &Request::borderless, "Remove the window frame and title bar"},
};

std::string range(const Option& option) {
  return "[" + std::to_string(option.minimum) + "," + std::to_string(option.maximum) + "]";
}

[[noreturn]] void invalid(const Option& option, const std::string& reason) {
  throw Error(ErrorKind::Invalid, option.name, std::string(option.name) + " " + reason);
}

uint32_t parseUint(const Option& option, std::string_view value) {
  uint32_t result{};
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
  if (error != std::errc{} || end != value.data() + value.size() ||
      result < option.minimum || result > option.maximum)
    invalid(option, "must be an integer in " + range(option) + ", got " + std::string(value));
  return result;
}

float parseFloat(const Option& option, std::string_view value) {
  std::size_t count{};
  float result{};
  try {
    result = std::stof(std::string(value), &count);
  } catch (const std::logic_error&) {
    invalid(option, "requires a finite number, got " + std::string(value));
  }
  if (count != value.size() || !std::isfinite(result))
    invalid(option, "requires a finite number, got " + std::string(value));
  return result;
}

void assign(Request& request, const Option& option, std::string_view value) {
  std::visit([&](auto field) {
    using T = decltype(field);
    auto& target = request.*field;
    if constexpr (std::is_same_v<T, bool Request::*> || std::is_same_v<T, Field<bool>>)
      target = option.enabled;
    else if constexpr (std::is_same_v<T, Field<std::string>>)
      target = std::string(value);
    else if constexpr (std::is_same_v<T, Field<uint32_t>>)
      target = parseUint(option, value);
    else if constexpr (std::is_same_v<T, Field<int32_t>>)
      target = value == "-1" || value == "default" ? -1 : static_cast<int32_t>(parseUint(option, value));
    else if constexpr (std::is_same_v<T, Field<float>>)
      target = parseFloat(option, value);
    else if constexpr (std::is_same_v<T, Field<Technique>>) {
      target = findTechnique(value);
      if (!target) invalid(option, "does not recognize " + std::string(value) + ". See --help");
    }
  }, option.field);
}

std::string extension(std::string_view path, bool allowDotfile = false) {
  const auto dot = path.rfind('.');
  if (dot == std::string_view::npos || (!allowDotfile && (dot == 0 || path[dot-1] == '/' || path[dot-1] == '\\'))) return {};
  std::string ext(path.substr(dot));
  for (auto& ch : ext) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  return ext;
}

}  // namespace

Error::Error(ErrorKind kind, std::string_view option, const std::string& detail)
    : std::invalid_argument(detail), kind(kind), option(option) {}

bool auxiliaryModel(std::string_view path) {
  const auto ext = extension(path, true);
  return ext == ".bim" || ext == ".ifc" || ext == ".ifcx" || ext == ".usd" ||
         ext == ".usda" || ext == ".usdc" || ext == ".usdz" || ext == ".vdb";
}

Sources resolveSources(const Request& r, std::string_view defaultModel,
                       std::size_t volumeSources, bool hasPoseSource) {
  if (r.reviewProject && (r.model || r.bimModel || volumeSources))
    throw Error(ErrorKind::Conflict, "--review-project", "--review-project supplies the source models for the review");
  Sources sources;
  if (!r.reviewProject && (!volumeSources || r.model || r.bimModel))
    sources.primary = r.model.value_or(std::string(defaultModel));
  if (r.bimModel) {
    sources.auxiliary = *r.bimModel;
  } else if (auxiliaryModel(sources.primary)) {
    sources.auxiliary.swap(sources.primary);
    sources.promoted = true;
  }
  if (!r.sensorCamera && !r.writeSensorLabels) return sources;

  const auto primary = extension(sources.primary);
  const auto auxiliary = extension(sources.auxiliary);
  const bool single = !volumeSources && !hasPoseSource;
  sources.gltfCapture = single && (primary == ".glb" || primary == ".gltf") && sources.auxiliary.empty();
  const bool bimCapture = single && (auxiliary == ".ifc" || auxiliary == ".ifcx" || auxiliary == ".bim") &&
                          sources.primary.empty();
  if (r.writeSensorLabels && !sources.gltfCapture)
    throw Error(ErrorKind::Conflict, "--write-sensor-gltf-labels",
                "--write-sensor-gltf-labels requires one glTF or GLB model");
  if (!r.sensorCamera) return sources;
  if (!sources.gltfCapture && !bimCapture)
    throw Error(ErrorKind::Conflict, "--sensor-camera",
                "--sensor-camera requires a single IFC, IFCX, BIM, glTF or GLB model");
  if (sources.gltfCapture && !r.sensorLabels)
    throw Error(ErrorKind::Conflict, "--sensor-gltf-labels", "A glTF sensor capture requires --sensor-gltf-labels FILE");
  if (bimCapture && (r.sensorLabels || r.sensorNormals))
    throw Error(ErrorKind::Conflict, r.sensorLabels ? "--sensor-gltf-labels" : "--sensor-normals",
                "--sensor-gltf-labels and --sensor-normals require a glTF or GLB model");
  if (bimCapture && r.sensorPose)
    throw Error(ErrorKind::Conflict, "--sensor-gltf-object-pose",
                "--sensor-gltf-object-pose requires a glTF or GLB model without --animation-clip");
  return sources;
}

namespace {
void validate(const Request& r) {
  if (r.sensorHeadless && !r.sensorCamera && !r.writeSensorLabels)
    throw Error(ErrorKind::Conflict, "--sensor-headless",
                "--sensor-headless requires --sensor-camera or --write-sensor-gltf-labels");
  if (r.screenshotOffscreen) {
    auto ext = r.screenshot ? extension(*r.screenshot) : std::string{};
    if (ext != ".png" && ext != ".exr")
      throw Error(ErrorKind::Conflict, "--screenshot-offscreen",
                  "--screenshot-offscreen requires --screenshot FILE.png or FILE.exr");
  }
  if (r.writeSensorLabels && (r.sensorCamera || r.screenshot || r.captureSequence))
    throw Error(ErrorKind::Conflict, "--write-sensor-gltf-labels",
                "--write-sensor-gltf-labels is a separate metadata export");
  if (!r.sensorCamera && (r.sensorOutput || r.sensorLabels || r.sensorPose || r.sensorNormals))
    throw Error(ErrorKind::Conflict, "--sensor-camera",
                "Sensor trajectory, output, benchmark, labels and poses require --sensor-camera");
  if (r.sensorCamera && !r.sensorOutput)
    throw Error(ErrorKind::Conflict, "--sensor-camera", "--sensor-camera requires --sensor-output DIRECTORY");
  if (r.sensorCamera && (r.screenshot || r.captureSequence))
    throw Error(ErrorKind::Conflict, "--sensor-camera", "--sensor-camera owns the capture sequence and output format");
  if (r.sensorCamera && ((r.technique && *r.technique != Technique::DeferredRaster) ||
                         (r.msaa && *r.msaa != 1) || r.taa == true))
    throw Error(ErrorKind::Conflict, "--sensor-camera",
                "--sensor-camera requires Lit Deferred raster at native resolution with 1x MSAA and TAA disabled");
  if (r.taa && r.msaa) {
    try {
      temporal::validateSettings({.enabled = *r.taa}, *r.msaa);
    } catch (const std::invalid_argument& error) {
      throw Error(ErrorKind::Conflict, "--msaa", error.what());
    }
  }
  if (r.model || r.reviewProject) (void)resolveSources(r, {});
}
}  // namespace

Request parse(int argc, const char* const argv[], const FeatureHandler& feature) {
  Request request;
  for (int i = 1; i < argc; ++i) {
    std::string_view token = argv[i] ? argv[i] : "";
    const auto* option = std::ranges::find_if(options, [&](const Option& entry) {
      return token == entry.name || (!entry.alias.empty() && token == entry.alias);
    });
    if (option == std::end(options)) {
      if (!token.starts_with("--") && !request.model) request.model = token;
      else if (!feature || !feature(token, i))
        throw Error(ErrorKind::Unknown, token, "unknown argument: " + std::string(token));
      continue;
    }
    std::string_view value;
    if (option->arity()) {
      if (++i >= argc || !argv[i] || (value = argv[i]).starts_with("--") ||
          (value.empty() && !option->allowsEmpty()))
        throw Error(ErrorKind::Missing, token, "missing value for " + std::string(token));
    }
    assign(request, *option, value);
  }
  validate(request);
  return request;
}

std::vector<std::string> arguments(const Request& request) {
  std::vector<std::string> result;
  for (const auto& option : options) {
    std::visit([&](auto field) {
      using T = decltype(field);
      const auto& value = request.*field;
      if constexpr (std::is_same_v<T, bool Request::*> || std::is_same_v<T, Field<bool>>) {
        if (value == option.enabled) result.emplace_back(option.name);
      } else if (value) {
        result.emplace_back(option.name);
        if constexpr (std::is_same_v<T, Field<std::string>>) result.push_back(*value);
        else if constexpr (std::is_same_v<T, Field<Technique>>) result.emplace_back(techniqueName(*value));
        else if constexpr (std::is_same_v<T, Field<float>>) {
          char buffer[64];
          const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), *value);
          if (error != std::errc{}) invalid(option, "could not encode number");
          result.emplace_back(buffer, end);
        } else result.push_back(std::to_string(*value));
      }
    }, option.field);
  }
  // Apply the same lexical, range and combination checks to programmatic callers.
  std::vector<const char*> argv{"renderer"};
  for (const auto& arg : result) argv.push_back(arg.c_str());
  if (parse(static_cast<int>(argv.size()), argv.data()) != request)
    throw std::logic_error("Renderer argument serialization lost a launch field");
  return result;
}

std::string help() {
  std::ostringstream text;
  for (const auto& option : options) {
    std::string label(option.name);
    if (option.arity()) {
      const auto type = option.type();
      label += type == "path" ? " PATH" : type == "technique" ? " NAME" : type == "float" ? " F" : " N";
    }
    text << "  " << std::left << std::setw(30) << label << ' ' << option.help;
    if (!option.alias.empty()) text << " (alias " << option.alias << ')';
    if (option.type() == "uint" && (option.maximum != maxUint || option.minimum))
      text << ' ' << range(option);
    if (option.type() == "technique") {
      text << "\n    Choices";
      for (auto name : techniques) text << ' ' << name;
      text << "\n    Forward aliases";
      for (auto name : forwardAliases) text << ' ' << name;
    }
    text << '\n';
  }
  return text.str();
}

std::string description() {
  using Json = nlohmann::json;
  Json entries = Json::array();
  for (const auto& option : options) {
    Json entry{{"name", option.name}, {"aliases", Json::array()}, {"type", option.type()},
               {"arity", option.arity()}, {"defaultOwner", "AppConfig"}, {"help", option.help}};
    if (!option.alias.empty()) entry["aliases"].push_back(option.alias);
    if (option.type() == "uint" || option.type() == "variant") {
      entry["minimum"] = option.minimum;
      entry["maximum"] = option.maximum;
      if (option.type() == "variant") entry["defaultValues"] = {"-1", "default"};
    } else if (option.type() == "technique") {
      entry["choices"] = techniques;
      for (auto alias : forwardAliases) {
        entry["choices"].push_back(alias);
        entry["valueAliases"][alias] = techniqueName(Technique::ForwardRaster);
      }
    } else if (option.type() == "path") entry["allowEmpty"] = option.allowsEmpty();
    else if (option.type() == "float") entry["finite"] = true;
    if (option.name == "--trusted-metadata") entry["defaultOwner"] = "MetadataPolicy";
    entries.push_back(std::move(entry));
  }
  return Json{{"schema", "container.renderer-launch-options"}, {"version", 1},
              {"options", std::move(entries)}}.dump(2) + '\n';
}

}  // namespace container::launch
