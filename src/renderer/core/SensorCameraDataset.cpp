#include "Container/renderer/core/SensorCameraDataset.h"
#include "Container/utility/SceneData.h"

#include <nlohmann/json.hpp>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace container::renderer {
namespace {

using Json = nlohmann::json;

struct Coordinate { double x, y; };
struct Distorted {
  double x, y, xx, xy, yy;
  bool finite() const {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(xx) &&
           std::isfinite(xy) && std::isfinite(yy);
  }
};

Distorted forward(Coordinate point, const robotics::SensorCameraDistortion& lens) {
  const auto x = point.x, y = point.y, radius = x * x + y * y;
  const auto radial = 1 + radius * (lens.k1 + radius * (lens.k2 + radius * lens.k3));
  const auto derivative = 2 * (lens.k1 + radius * (2 * lens.k2 + radius * 3 * lens.k3));
  return {x * radial + 2 * lens.p1 * x * y + lens.p2 * (radius + 2 * x * x),
          y * radial + lens.p1 * (radius + 2 * y * y) + 2 * lens.p2 * x * y,
          radial + x * x * derivative + 2 * lens.p1 * y + 6 * lens.p2 * x,
          x * y * derivative + 2 * lens.p1 * x + 2 * lens.p2 * y,
          radial + y * y * derivative + 6 * lens.p1 * y + 2 * lens.p2 * x};
}

std::optional<Coordinate> sourceCoordinate(uint32_t x, uint32_t y,
                                           const robotics::SensorCameraSettings& camera) {
  const Coordinate pixel{double(x) + .5, double(y) + .5};
  if (!camera.distortion) return pixel;
  const auto& lens = *camera.distortion;
  if (lens.k1 == 0 && lens.k2 == 0 && lens.k3 == 0 && lens.p1 == 0 && lens.p2 == 0) return pixel;
  const Coordinate target{(pixel.x - camera.cx) / camera.fx, (pixel.y - camera.cy) / camera.fy};
  auto ideal = target;
  // Pull distorted output centres back into the ideal rendered image. A
  // bounded damped Newton solve rejects singular/folded local mappings.
  for (unsigned iteration = 0; iteration < 24; ++iteration) {
    const auto value = forward(ideal, lens);
    const auto determinant = value.xx * value.yy - value.xy * value.xy;
    if (!value.finite() || !(value.xx > 0 && value.yy > 0 && determinant > 1e-14) ||
        !std::isfinite(determinant)) return std::nullopt;
    const auto dx = value.x - target.x, dy = value.y - target.y;
    const auto error = std::max(std::abs(dx * camera.fx), std::abs(dy * camera.fy));
    if (error <= 1e-7) {
      const Coordinate source{ideal.x * camera.fx + camera.cx, ideal.y * camera.fy + camera.cy};
      if (std::isfinite(source.x) && std::isfinite(source.y) && source.x >= 0 && source.y >= 0 &&
          source.x < camera.width && source.y < camera.height) return source;
      return std::nullopt;
    }
    const Coordinate delta{(value.yy * dx - value.xy * dy) / determinant,
                            (value.xx * dy - value.xy * dx) / determinant};
    if (!std::isfinite(delta.x) || !std::isfinite(delta.y)) return std::nullopt;
    bool improved = false;
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
      const auto scale = std::ldexp(1.0, -static_cast<int>(attempt));
      const Coordinate next{ideal.x - scale * delta.x, ideal.y - scale * delta.y};
      const auto projected = forward(next, lens);
      const auto nextError = std::max(std::abs((projected.x - target.x) * camera.fx),
                                      std::abs((projected.y - target.y) * camera.fy));
      if (projected.finite() && std::isfinite(nextError) && nextError < error) {
        ideal = next;
        improved = true;
        break;
      }
    }
    if (!improved) return std::nullopt;
  }
  return std::nullopt;
}

struct ObjectLabel { uint32_t instanceId, classId; };

ObjectLabel labelFor(uint32_t id, std::span<const robotics::BimSensorLabel> labels) {
  if (id == gpu::kPickIdNone) return {};
  const auto slot = id & gpu::kPickIdObjectMask;
  if ((id & ~gpu::kPickIdObjectMask) != gpu::kPickIdBimMask || slot == 0 || slot > labels.size())
    throw std::invalid_argument("Sensor camera surface contains an unmapped BIM pick ID");
  const auto label = labels[slot - 1];
  if (label.instanceId == 0 || label.semanticId == 0)
    throw std::invalid_argument("Sensor camera BIM surface lacks an instance or semantic label");
  return {label.instanceId, label.semanticId};
}

ObjectLabel labelFor(uint32_t id, std::span<const GltfSensorObjectLabel> labels) {
  if (id == gpu::kPickIdNone) return {};
  if (id > gpu::kPickIdObjectMask || id > labels.size())
    throw std::invalid_argument("Sensor camera surface contains an unmapped glTF pick ID");
  const auto label = labels[id - 1];
  if ((label.instanceId == 0) != (label.classId == 0))
    throw std::invalid_argument("Sensor camera glTF labels require both IDs or neither");
  return {label.instanceId, label.classId};
}

template <class Label>
std::vector<robotics::OpticalFlowSurfacePixel> opticalFlowSurfaces(
    std::span<const SceneDataCapturePixel> surfaces, std::span<const Label> labels) {
  std::vector<robotics::OpticalFlowSurfacePixel> result;
  result.reserve(surfaces.size());
  for (const auto& surface : surfaces)
    result.push_back({surface.depth, labelFor(surface.objectId, labels).instanceId});
  return result;
}

float rgb(std::span<const float> pixels, uint32_t width, uint32_t height, Coordinate source, size_t channel) {
  const auto x = std::clamp(source.x - .5, 0.0, double(width - 1));
  const auto y = std::clamp(source.y - .5, 0.0, double(height - 1));
  const auto x0 = static_cast<uint32_t>(x), y0 = static_cast<uint32_t>(y);
  const auto x1 = std::min(x0 + 1, width - 1), y1 = std::min(y0 + 1, height - 1);
  const auto sample = [&](uint32_t column, uint32_t row) { return double(pixels[4 * (size_t(row) * width + column) + channel]); };
  return static_cast<float>(std::lerp(std::lerp(sample(x0, y0), sample(x1, y0), x - x0),
                                      std::lerp(sample(x0, y1), sample(x1, y1), x - x0), y - y0));
}

uint64_t mix(uint64_t value) {
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31);
}

double normal(uint64_t key) {
  const auto first = double(mix(key) >> 11) * 0x1.0p-53;
  const auto second = double(mix(key + 0x9e3779b97f4a7c15ULL) >> 11) * 0x1.0p-53;
  return std::sqrt(-2 * std::log(1 - first)) * std::cos(2 * std::numbers::pi * second);
}

// Separate streams so changing RGB noise or dropout never shifts legacy
// depth noise on any other output pixel.
constexpr uint64_t rgbNoiseStream = 0x7267622d6e6f6973ULL;
constexpr uint64_t depthDropoutStream = 0x64657074682d6472ULL;

Json matrix(const glm::dmat4& value) {
  Json columns = Json::array();
  for (glm::length_t column = 0; column < 4; ++column)
    columns.push_back({value[column].x, value[column].y, value[column].z, value[column].w});
  return columns;
}

Json viewIntrinsics(const robotics::SensorCameraSettings& settings) {
  return {{"width", settings.width}, {"height", settings.height}, {"fx", settings.fx},
          {"fy", settings.fy}, {"cx", settings.cx}, {"cy", settings.cy},
          {"nearMeters", settings.nearMeters}, {"farMeters", settings.farMeters}};
}

// TinyEXR's memory writer takes mutable plane pointers but only reads them.
template <class T>
unsigned char* planeBytes(const std::vector<T>& data) {
  return reinterpret_cast<unsigned char*>(const_cast<T*>(data.data()));
}

EncodedSensorCameraFrame encodeUncompressedExr(uint32_t width, uint32_t height,
                                               std::span<EXRChannelInfo> channels, std::span<int> types,
                                               std::span<unsigned char*> images) {
  EXRHeader header;
  InitEXRHeader(&header);
  header.num_channels = static_cast<int>(channels.size());
  header.channels = channels.data();
  header.pixel_types = types.data();
  header.requested_pixel_types = types.data();
  header.compression_type = TINYEXR_COMPRESSIONTYPE_NONE;
  EXRImage image;
  InitEXRImage(&image);
  image.width = static_cast<int>(width);
  image.height = static_cast<int>(height);
  image.num_channels = header.num_channels;
  image.images = images.data();
  EncodedSensorCameraFrame encoded;
  unsigned char* bytes = nullptr;
  const char* error = nullptr;
  encoded.exrSize = SaveEXRImageToMemory(&image, &header, &bytes, &error);
  encoded.exr.reset(bytes);
  const std::unique_ptr<const char, decltype(&FreeEXRErrorMessage)> message(error, &FreeEXRErrorMessage);
  if (!encoded.exr || encoded.exrSize == 0)
    throw std::runtime_error(std::string("Sensor camera EXR encoding failed: ") + (message ? message.get() : "unknown error"));
  return encoded;
}

template <class Label>
EncodedSensorCameraFrame encodeFrame(
    std::span<const float> rgba, std::span<const SceneDataCapturePixel> surfaces,
    std::span<const Label> objectLabels, const robotics::SensorCameraSettings& settings,
    const robotics::SensorCameraFrame& frame, bool includeNormals,
    std::span<const glm::dmat4> movingBimWorldDeltas = {}) {
  constexpr bool gltf = std::is_same_v<Label, GltfSensorObjectLabel>;
  constexpr const char* classChannel = gltf ? "ClassID" : "SemanticID";
  robotics::validateSensorCameraSettings(settings);
  robotics::validateSensorCameraFrame(frame);
  const bool rgbNoiseEnabled = settings.rgbNoiseStdDevLinear > 0;
  const bool appearanceEnabled = settings.appearance &&
      (settings.appearance->lightingVariation > 0 || settings.appearance->materialVariation > 0);
  const bool groundTruthEnabled = rgbNoiseEnabled || settings.depthDropoutProbability > 0 || appearanceEnabled;
  constexpr auto maximum = std::numeric_limits<int>::max();
  const auto bytesPerPixel = (6 + int(groundTruthEnabled) + (includeNormals ? 3 : 0)) * 4;
  const auto count = uint64_t(settings.width) * settings.height;
  if (settings.width > uint32_t(maximum / bytesPerPixel) || settings.height > uint32_t(maximum) ||
      surfaces.size() != count || rgba.size() != count * 4)
    throw std::invalid_argument("Sensor camera input dimensions do not match its aligned host buffers");
  // Fail before encoding even when distortion would crop an invalid input ID.
  for (size_t pixel = 0; pixel < surfaces.size(); ++pixel) {
    for (size_t channel = 0; channel < 3; ++channel)
      if (!std::isfinite(rgba[4 * pixel + channel]))
        throw std::invalid_argument("Sensor camera scene-linear RGB must be finite");
    const auto& surface = surfaces[pixel];
    (void)labelFor(surface.objectId, objectLabels);
    if (surface.objectId == gpu::kPickIdNone) continue;
    if (!(surface.depth > 0) || !std::isfinite(surface.depth))
      throw std::invalid_argument(gltf ? "Sensor camera glTF surface has invalid axial metric depth"
                                      : "Sensor camera BIM surface has invalid axial metric depth");
    if (includeNormals &&
        (!std::isfinite(surface.normalX) || !std::isfinite(surface.normalY) || !std::isfinite(surface.normalZ)))
      throw std::invalid_argument("Sensor camera glTF surface has an invalid shading normal");
  }
  std::array<std::vector<float>, 4> colorsAndDepth;
  for (auto& plane : colorsAndDepth) plane.resize(static_cast<size_t>(count));
  std::vector<float> groundTruthDepth(groundTruthEnabled ? static_cast<size_t>(count) : 0);
  std::vector<uint32_t> instances(static_cast<size_t>(count)), classes(static_cast<size_t>(count));
  std::array<std::vector<float>, 3> normals;
  if (includeNormals)
    for (auto& plane : normals) plane.resize(static_cast<size_t>(count));
  uint64_t unmapped = 0, rangeRejected = 0, depthDropped = 0;
  const auto depthKey = mix(mix(settings.depthNoiseSeed) ^ frame.sampleIndex);
  const auto dropoutKey = mix(depthKey ^ depthDropoutStream);
  const auto rgbKey = mix(mix(settings.rgbNoiseSeed ^ rgbNoiseStream) ^ frame.sampleIndex);
  for (uint32_t y = 0; y < settings.height; ++y) {
    for (uint32_t x = 0; x < settings.width; ++x) {
      const auto destination = size_t(y) * settings.width + x;
      const auto source = sourceCoordinate(x, y, settings);
      if (!source) { ++unmapped; continue; }
      for (size_t channel = 0; channel < 3; ++channel) {
        auto sample = rgb(rgba, settings.width, settings.height, *source, channel);
        if (rgbNoiseEnabled) {
          const auto error = settings.rgbNoiseStdDevLinear * normal(mix(rgbKey ^ uint64_t(3 * destination + channel)));
          sample = static_cast<float>(std::clamp(sample + error, 0.0, double(std::numeric_limits<float>::max())));
        }
        colorsAndDepth[channel][destination] = sample;
      }
      // Pixel centres use edge coordinates; floor selects the nearest centre,
      // with exact half-way ties toward increasing image coordinates.
      const auto sourcePixel = size_t(static_cast<uint32_t>(source->y)) * settings.width +
                               static_cast<uint32_t>(source->x);
      const auto& surface = surfaces[sourcePixel];
      if (surface.objectId == gpu::kPickIdNone) continue;
      const auto label = labelFor(surface.objectId, objectLabels);
      double depth = surface.depth;
      if (depth < settings.nearMeters || depth > settings.farMeters) { ++rangeRejected; continue; }
      const auto storeSurfaceChannels = [&] {
        instances[destination] = label.instanceId;
        classes[destination] = label.classId;
        if (includeNormals) {
          // Match rendererToRosTransform(1): renderer -Z forward, -X left and +Y up.
          normals[0][destination] = -surface.normalZ;
          normals[1][destination] = -surface.normalX;
          normals[2][destination] = surface.normalY;
        }
      };
      if (groundTruthEnabled) {
        groundTruthDepth[destination] = surface.depth;
        storeSurfaceChannels();
      }
      if (settings.depthDropoutProbability > 0) {
        const auto uniform = double(mix(dropoutKey ^ uint64_t(destination)) >> 11) * 0x1.0p-53;
        if (uniform < settings.depthDropoutProbability) { ++depthDropped; continue; }
      }
      if (settings.depthNoiseStdDevMeters > 0)
        depth += settings.depthNoiseStdDevMeters * normal(mix(depthKey ^ uint64_t(destination)));
      if (!std::isfinite(depth) || depth < settings.nearMeters || depth > settings.farMeters ||
          depth > std::numeric_limits<float>::max()) { ++rangeRejected; continue; }
      const auto storedDepth = static_cast<float>(depth);
      if (!(storedDepth > 0) || storedDepth < settings.nearMeters || storedDepth > settings.farMeters) {
        ++rangeRejected;
        continue;
      }
      colorsAndDepth[3][destination] = storedDepth;
      if (!groundTruthEnabled) storeSurfaceChannels();
    }
  }

  std::array<EXRChannelInfo, 10> channels{};
  std::array<int, 10> types{};
  std::array<unsigned char*, 10> images{};
  int channelCount = 0;
  const auto addChannel = [&](const char* name, int type, auto& plane) {
    std::memcpy(channels[channelCount].name, name, std::strlen(name) + 1);
    types[channelCount] = type;
    images[channelCount] = reinterpret_cast<unsigned char*>(plane.data());
    ++channelCount;
  };
  addChannel("B", TINYEXR_PIXELTYPE_FLOAT, colorsAndDepth[2]);
  if constexpr (gltf) addChannel(classChannel, TINYEXR_PIXELTYPE_UINT, classes);
  addChannel("G", TINYEXR_PIXELTYPE_FLOAT, colorsAndDepth[1]);
  if (groundTruthEnabled) addChannel("GroundTruthZ", TINYEXR_PIXELTYPE_FLOAT, groundTruthDepth);
  addChannel("InstanceID", TINYEXR_PIXELTYPE_UINT, instances);
  if (includeNormals) {
    addChannel("N.X", TINYEXR_PIXELTYPE_FLOAT, normals[0]);
    addChannel("N.Y", TINYEXR_PIXELTYPE_FLOAT, normals[1]);
    addChannel("N.Z", TINYEXR_PIXELTYPE_FLOAT, normals[2]);
  }
  addChannel("R", TINYEXR_PIXELTYPE_FLOAT, colorsAndDepth[0]);
  if constexpr (!gltf) addChannel(classChannel, TINYEXR_PIXELTYPE_UINT, classes);
  addChannel("Z", TINYEXR_PIXELTYPE_FLOAT, colorsAndDepth[3]);
  auto encoded = encodeUncompressedExr(settings.width, settings.height,
      std::span(channels).first(channelCount), std::span(types).first(channelCount), std::span(images).first(channelCount));
  Json distortion = nullptr;
  if (settings.distortion) {
    const auto& lens = *settings.distortion;
    distortion = {{"model", "Brown-Conrady"}, {"k1", lens.k1}, {"k2", lens.k2},
                   {"p1", lens.p1}, {"p2", lens.p2}, {"k3", lens.k3}};
  }
  Json metadata{{"schema", "container.sensor-camera-frame"}, {"version", gltf ? 2 : 1},
      {"tick", frame.tick}, {"seconds", frame.seconds}, {"sampleIndex", frame.sampleIndex},
      {"intrinsics", viewIntrinsics(settings)},
      {"worldFromCamera", matrix(frame.worldFromCamera)}, {"worldFrame", "REP-103 metres"},
      {"cameraAxes", "+X right, +Y up, -Z forward"}, {"matrixLayout", "column-major"},
      {"imageOrigin", "top-left"}, {"pixelCenters", "i+0.5,j+0.5"}, {"backgroundId", 0},
      {"channels", {{"R", "scene-linear FLOAT"}, {"G", "scene-linear FLOAT"}, {"B", "scene-linear FLOAT"},
                    {"Z", "axial metres FLOAT; zero invalid/background"}, {"InstanceID", "UINT"}, {classChannel, "UINT"}}},
      {"distortion", distortion}, {"resampling", {{"RGB", "bilinear"}, {"depthAndLabels", "nearest, same source coordinate"},
                                                  {"unmapped", "all channels zero"}}},
      {"depthNoise", {{"model", "independent Gaussian"}, {"stdDevMeters", settings.depthNoiseStdDevMeters},
                      {"seed", settings.depthNoiseSeed}, {"key", "seed,sampleIndex,destinationPixel"},
                      {"outOfRange", "zero depth and labels; RGB retained"}}},
      {"unmappedPixelCount", unmapped}, {"rangeRejectedPixelCount", rangeRejected}};
  if constexpr (gltf) {
    metadata["sourceKind"] = "gltf";
    metadata["surfacePolicy"] = "opaque and alpha-mask surfaces";
    metadata["unlabelledSurface"] = "Zero InstanceID and ClassID. RGB and valid depth are retained.";
    if (includeNormals) {
      metadata["normalSpace"] = "REP-103 world";
      metadata["normalAxes"] = "+X forward, +Y left, +Z up";
      metadata["normalSource"] = "G-buffer shading normals with normal maps and double-sided back-face orientation";
      metadata["normalValidity"] = groundTruthEnabled ? "Nonzero GroundTruthZ" : "Nonzero Z";
      metadata["resampling"]["normals"] = "nearest, same source coordinate as depth and labels";
      constexpr const char* normalEncoding = "FLOAT shading normal component";
      metadata["channels"].update({{"N.X", normalEncoding}, {"N.Y", normalEncoding}, {"N.Z", normalEncoding}});
    }
  } else if (!movingBimWorldDeltas.empty()) {
    auto deltas = Json::array();
    for (const auto& delta : movingBimWorldDeltas) deltas.push_back(matrix(delta));
    metadata["bimMovingWorldDeltas"] = std::move(deltas);
  }
  if (groundTruthEnabled) {
    metadata["channels"]["GroundTruthZ"] = "axial metres FLOAT before observation noise; zero invalid/background";
    metadata["depthNoise"]["dropoutProbability"] = settings.depthDropoutProbability;
    metadata["depthNoise"]["outOfRange"] = "zero observed depth; ground truth and labels retained";
    metadata["depthDroppedPixelCount"] = depthDropped;
  }
  if (rgbNoiseEnabled)
    metadata["rgbNoise"] = {{"model", "independent Gaussian read noise"}, {"stdDevLinear", settings.rgbNoiseStdDevLinear},
                            {"seed", settings.rgbNoiseSeed}, {"key", "seed,sampleIndex,destinationPixel,channel"}};
  if (settings.appearance)
    metadata["appearance"] = {{"seed", settings.appearance->seed},
                              {"lightingVariation", settings.appearance->lightingVariation},
                              {"materialVariation", settings.appearance->materialVariation}};
  encoded.metadataJson = metadata.dump(2) + '\n';
  return encoded;
}

} // namespace

void EncodedSensorCameraFrame::FreeExr::operator()(unsigned char* bytes) const noexcept { std::free(bytes); }

EncodedSensorCameraFrame encodeSensorCameraFrame(
    std::span<const float> rgba, std::span<const SceneDataCapturePixel> surfaces,
    std::span<const robotics::BimSensorLabel> objectLabels,
    const robotics::SensorCameraSettings& settings, const robotics::SensorCameraFrame& frame,
    std::span<const glm::dmat4> movingBimWorldDeltas) {
  return encodeFrame(rgba, surfaces, objectLabels, settings, frame, false, movingBimWorldDeltas);
}

EncodedSensorCameraFrame encodeGltfSensorCameraFrame(
    std::span<const float> rgba, std::span<const SceneDataCapturePixel> surfaces,
    std::span<const GltfSensorObjectLabel> objectLabels,
    const robotics::SensorCameraSettings& settings, const robotics::SensorCameraFrame& frame,
    bool includeNormals) {
  return encodeFrame(rgba, surfaces, objectLabels, settings, frame, includeNormals);
}

EncodedSensorCameraFrame encodeStereoCorrespondenceFrame(
    const robotics::StereoCorrespondence& correspondence, uint32_t width, uint32_t height,
    const robotics::SensorCameraFrame& left, const robotics::SensorCameraFrame& right) {
  robotics::validateSensorCameraFrame(left);
  robotics::validateSensorCameraFrame(right);
  if (left.tick != right.tick || left.sampleIndex != right.sampleIndex || left.seconds != right.seconds)
    throw std::invalid_argument("Stereo correspondence requires two eyes at the same committed camera tick");
  const auto count = uint64_t(width) * height;
  if (!width || !height || width > 8192 || height > 8192 || count > 8'388'608)
    throw std::invalid_argument("Stereo correspondence image dimensions are outside the sensor limits");
  for (const auto* plane : {&correspondence.left, &correspondence.right}) {
    if (plane->disparityPixels.size() != count || plane->status.size() != count)
      throw std::invalid_argument("Stereo disparity and status dimensions differ from the calibrated raster");
    for (size_t i = 0; i < count; ++i) {
      const auto status = plane->status[i];
      const auto disparity = plane->disparityPixels[i];
      if (status > static_cast<uint32_t>(robotics::StereoMatchStatus::Unresolved) ||
          (status == static_cast<uint32_t>(robotics::StereoMatchStatus::Valid) ?
              !std::isfinite(disparity) : !std::isnan(disparity)))
        throw std::invalid_argument("Stereo disparity values do not match their validity codes");
    }
  }
  constexpr std::array names{"LeftDisparity", "LeftStatus", "RightDisparity", "RightStatus"};
  std::array<EXRChannelInfo, names.size()> channels{};
  for (size_t channel = 0; channel < names.size(); ++channel)
    std::memcpy(channels[channel].name, names[channel], std::strlen(names[channel]) + 1);
  std::array types{TINYEXR_PIXELTYPE_FLOAT, TINYEXR_PIXELTYPE_UINT, TINYEXR_PIXELTYPE_FLOAT, TINYEXR_PIXELTYPE_UINT};
  std::array images{planeBytes(correspondence.left.disparityPixels), planeBytes(correspondence.left.status),
                    planeBytes(correspondence.right.disparityPixels), planeBytes(correspondence.right.status)};
  auto encoded = encodeUncompressedExr(width, height, channels, types, images);
  const Json metadata{{"schema", "container.stereo-camera-frame"}, {"version", 1},
      {"tick", left.tick}, {"seconds", left.seconds}, {"sampleIndex", left.sampleIndex},
      {"width", width}, {"height", height}, {"imageOrigin", "top-left"}, {"pixelCenters", "i+0.5,j+0.5"},
      {"cameraAxes", "+X right, +Y up, -Z forward"}, {"worldFrame", "REP-103 metres"}, {"matrixLayout", "column-major"},
      {"leftWorldFromCamera", matrix(left.worldFromCamera)}, {"rightWorldFromCamera", matrix(right.worldFromCamera)},
      {"channels", {{"LeftDisparity", "signed pixels FLOAT"}, {"RightDisparity", "signed pixels FLOAT"},
                    {"LeftStatus", "UINT"}, {"RightStatus", "UINT"}}}};
  encoded.metadataJson = metadata.dump(2) + '\n';
  return encoded;
}

std::vector<robotics::OpticalFlowSurfacePixel> captureOpticalFlowSurfaces(
    std::span<const SceneDataCapturePixel> surfaces, std::span<const robotics::BimSensorLabel> objectLabels) {
  return opticalFlowSurfaces(surfaces, objectLabels);
}

std::vector<robotics::OpticalFlowSurfacePixel> captureOpticalFlowSurfaces(
    std::span<const SceneDataCapturePixel> surfaces, std::span<const GltfSensorObjectLabel> objectLabels) {
  return opticalFlowSurfaces(surfaces, objectLabels);
}

EncodedSensorCameraFrame encodeOpticalFlowFrame(
    const robotics::OpticalFlow& flow, const robotics::SensorCameraSettings& settings,
    const robotics::SensorCameraFrame& from, const robotics::SensorCameraFrame& to) {
  robotics::validateSensorCameraSettings(settings);
  robotics::validateSensorCameraFrame(from);
  robotics::validateSensorCameraFrame(to);
  if (to.sampleIndex <= from.sampleIndex || to.sampleIndex - from.sampleIndex != 1 ||
      to.tick <= from.tick || to.seconds <= from.seconds)
    throw std::invalid_argument("Optical flow requires adjacent recorded samples with strictly increasing times and ticks");

  using Status = robotics::OpticalFlowStatus;
  const auto count = size_t(settings.width) * settings.height;
  for (const auto* plane : {&flow.forward, &flow.backward}) {
    if (plane->uPixels.size() != count || plane->vPixels.size() != count || plane->status.size() != count)
      throw std::invalid_argument("Optical flow and status dimensions differ from the calibrated raster");
    for (size_t pixel = 0; pixel < count; ++pixel) {
      const auto status = plane->status[pixel];
      const auto u = plane->uPixels[pixel], v = plane->vPixels[pixel];
      const bool validVector = status == static_cast<uint32_t>(Status::Valid)
          ? std::isfinite(u) && std::isfinite(v) : std::isnan(u) && std::isnan(v);
      if (status > static_cast<uint32_t>(Status::InvalidSourceDepth) || !validVector)
        throw std::invalid_argument("Optical-flow vectors do not match their validity codes");
    }
  }

  constexpr std::array names{"BackwardStatus", "BackwardU", "BackwardV", "ForwardStatus", "ForwardU", "ForwardV"};
  std::array<EXRChannelInfo, names.size()> channels{};
  for (size_t channel = 0; channel < names.size(); ++channel)
    std::memcpy(channels[channel].name, names[channel], std::strlen(names[channel]) + 1);
  std::array types{TINYEXR_PIXELTYPE_UINT, TINYEXR_PIXELTYPE_FLOAT, TINYEXR_PIXELTYPE_FLOAT,
                   TINYEXR_PIXELTYPE_UINT, TINYEXR_PIXELTYPE_FLOAT, TINYEXR_PIXELTYPE_FLOAT};
  std::array images{planeBytes(flow.backward.status), planeBytes(flow.backward.uPixels), planeBytes(flow.backward.vPixels),
                    planeBytes(flow.forward.status), planeBytes(flow.forward.uPixels), planeBytes(flow.forward.vPixels)};
  auto encoded = encodeUncompressedExr(settings.width, settings.height, channels, types, images);
  const auto sample = [](const robotics::SensorCameraFrame& frame) {
    return Json{{"sampleIndex", frame.sampleIndex}, {"tick", frame.tick}, {"seconds", frame.seconds},
                {"worldFromCamera", matrix(frame.worldFromCamera)}};
  };
  const Json metadata{{"schema", "container.optical-flow-pair"}, {"version", 1},
      {"pairIndex", from.sampleIndex}, {"from", sample(from)}, {"to", sample(to)},
      {"deltaTicks", to.tick - from.tick}, {"deltaSeconds", to.seconds - from.seconds},
      {"intrinsics", viewIntrinsics(settings)}, {"imageOrigin", "top-left"}, {"pixelCenters", "i+0.5,j+0.5"},
      {"cameraAxes", "+X right, +Y up, -Z forward"}, {"worldFrame", "REP-103 metres"}, {"matrixLayout", "column-major"},
      {"flowConvention", "destination-minus-source-pixels"},
      {"channels", {{"BackwardU", "FLOAT pixels right"}, {"BackwardV", "FLOAT pixels down"}, {"BackwardStatus", "UINT"},
                    {"ForwardU", "FLOAT pixels right"}, {"ForwardV", "FLOAT pixels down"}, {"ForwardStatus", "UINT"}}}};
  encoded.metadataJson = metadata.dump(2) + '\n';
  return encoded;
}

} // namespace container::renderer
