#include "Container/renderer/core/SensorCameraDataset.h"
#include "Container/utility/SceneData.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace container::renderer;
using namespace container::robotics;
constexpr uint32_t bim = container::gpu::kPickIdBimMask;

struct Decoded {
  EXRHeader header;
  EXRImage image;
  const char* error{};
  Decoded() { InitEXRHeader(&header); InitEXRImage(&image); }
  ~Decoded() {
    FreeEXRImage(&image);
    FreeEXRHeader(&header);
    if (error) FreeEXRErrorMessage(error);
  }
  void read(const EncodedSensorCameraFrame& encoded) {
    EXRVersion version{};
    if (ParseEXRVersionFromMemory(&version, encoded.exr.get(), encoded.exrSize) != TINYEXR_SUCCESS ||
        ParseEXRHeaderFromMemory(&header, &version, encoded.exr.get(), encoded.exrSize, &error) != TINYEXR_SUCCESS)
      throw std::runtime_error(error ? error : "Could not parse dataset EXR");
    for (int channel = 0; channel < header.num_channels; ++channel)
      header.requested_pixel_types[channel] = header.pixel_types[channel];
    if (LoadEXRImageFromMemory(&image, &header, encoded.exr.get(), encoded.exrSize, &error) != TINYEXR_SUCCESS)
      throw std::runtime_error(error ? error : "Could not load dataset EXR");
  }
  int index(const char* name, int type) const {
    for (int channel = 0; channel < header.num_channels; ++channel)
      if (std::strcmp(header.channels[channel].name, name) == 0) {
        EXPECT_EQ(header.pixel_types[channel], type) << name;
        return channel;
      }
    throw std::runtime_error(std::string("Missing dataset channel ") + name);
  }
  const float* floats(const char* name) const {
    return reinterpret_cast<const float*>(image.images[index(name, TINYEXR_PIXELTYPE_FLOAT)]);
  }
  const uint32_t* integers(const char* name) const {
    return reinterpret_cast<const uint32_t*>(image.images[index(name, TINYEXR_PIXELTYPE_UINT)]);
  }
};

SensorCameraSettings camera(uint32_t width, uint32_t height) {
  SensorCameraSettings result;
  result.width = width;
  result.height = height;
  result.fx = result.fy = 1;
  result.cx = result.cy = .5;
  result.nearMeters = .1;
  result.farMeters = 10;
  return result;
}

std::vector<SceneDataCapturePixel> surfaces(std::initializer_list<float> depths) {
  std::vector<SceneDataCapturePixel> result;
  for (const auto depth : depths)
    result.push_back({.depth = depth, .objectId = bim | uint32_t(result.size() + 1)});
  return result;
}

TEST(SensorCameraDataset, RoundTripsAlignedFloatRgbDepthAndExactUintLabelsWithIndependentMetadata) {
  auto settings = camera(2, 2);
  SensorCameraFrame frame{.tick = 12, .seconds = .2, .sampleIndex = 2};
  frame.worldFromCamera[3] = {10, 20, 30, 1};
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  const std::array<float, 16> rgba{-.5f, .25f, .75f, nan, 2, 3, 4, 1, 1000, 16, 8, 1, 4, 8, 16, 1};
  const std::array<SceneDataCapturePixel, 4> pixels{{
      {nan, nan, nan, nan, 0}, {2.25f, 0, 0, 0, bim | 1},
      {3.5f, 0, 0, 0, bim | 2}, {4.75f, 0, 0, 0, bim | 1}}};
  const std::array labels{BimSensorLabel{0xf1234567u, 0xe2345678u}, BimSensorLabel{42, 7}};
  const auto encoded = encodeSensorCameraFrame(rgba, pixels, labels, settings, frame);
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  EXPECT_EQ(image.image.width, 2);
  EXPECT_EQ(image.image.height, 2);
  EXPECT_EQ(image.header.num_channels, 6);
  for (size_t pixel = 0; pixel < 4; ++pixel) {
    EXPECT_FLOAT_EQ(image.floats("R")[pixel], rgba[4 * pixel]);
    EXPECT_FLOAT_EQ(image.floats("G")[pixel], rgba[4 * pixel + 1]);
    EXPECT_FLOAT_EQ(image.floats("B")[pixel], rgba[4 * pixel + 2]);
  }
  const std::array<float, 4> depth{0, 2.25f, 3.5f, 4.75f};
  const std::array<uint32_t, 4> instances{0, 0xf1234567u, 42, 0xf1234567u};
  const std::array<uint32_t, 4> semantics{0, 0xe2345678u, 7, 0xe2345678u};
  for (size_t pixel = 0; pixel < 4; ++pixel) {
    EXPECT_FLOAT_EQ(image.floats("Z")[pixel], depth[pixel]);
    EXPECT_EQ(image.integers("InstanceID")[pixel], instances[pixel]);
    EXPECT_EQ(image.integers("SemanticID")[pixel], semantics[pixel]);
  }
  const auto metadata = nlohmann::json::parse(encoded.metadataJson);
  EXPECT_EQ(metadata.at("schema"), "container.sensor-camera-frame");
  EXPECT_EQ(metadata.at("tick"), 12);
  EXPECT_EQ(metadata.at("sampleIndex"), 2);
  EXPECT_DOUBLE_EQ(metadata.at("seconds").get<double>(), .2);
  EXPECT_EQ(metadata.at("worldFromCamera").at(3), nlohmann::json::array({10., 20., 30., 1.}));
  EXPECT_EQ(metadata.at("channels").at("InstanceID"), "UINT");
  EXPECT_EQ(metadata.at("backgroundId"), 0);
}

TEST(SensorCameraDataset, StereoExrAndPairMetadataRetainSignedZeroAndInvalidCorrespondences) {
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const auto valid = static_cast<uint32_t>(StereoMatchStatus::Valid);
  const auto occluded = static_cast<uint32_t>(StereoMatchStatus::Occluded);
  const auto outOfImage = static_cast<uint32_t>(StereoMatchStatus::OutOfImage);
  StereoCorrespondence planes{{{0.0f, nan, 2.5f}, {valid, occluded, valid}},
                              {{-2.5f, nan, 0.0f}, {valid, outOfImage, valid}}};
  const SensorCameraFrame left{.tick = 12, .seconds = .2, .sampleIndex = 2};
  const auto right = sensorStereoRightFrame(left, .12);
  const auto encoded = encodeStereoCorrespondenceFrame(planes, 3, 1, left, right);
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  EXPECT_EQ(image.header.num_channels, 4);
  EXPECT_FLOAT_EQ(image.floats("LeftDisparity")[0], 0);
  EXPECT_EQ(image.integers("LeftStatus")[0], valid);
  EXPECT_TRUE(std::isnan(image.floats("LeftDisparity")[1]));
  EXPECT_EQ(image.integers("LeftStatus")[1], occluded);
  EXPECT_FLOAT_EQ(image.floats("LeftDisparity")[2], 2.5);
  EXPECT_FLOAT_EQ(image.floats("RightDisparity")[0], -2.5);
  EXPECT_TRUE(std::isnan(image.floats("RightDisparity")[1]));
  EXPECT_EQ(image.integers("RightStatus")[1], outOfImage);
  EXPECT_FLOAT_EQ(image.floats("RightDisparity")[2], 0);
  EXPECT_EQ(image.integers("RightStatus")[2], valid);
  const auto metadata = nlohmann::json::parse(encoded.metadataJson);
  EXPECT_EQ(metadata.at("schema"), "container.stereo-camera-frame");
  EXPECT_EQ(metadata.at("tick"), 12);
  EXPECT_EQ(metadata.at("sampleIndex"), 2);
  EXPECT_EQ(metadata.at("leftWorldFromCamera").at(3), nlohmann::json::array({0., 0., 0., 1.}));
  EXPECT_EQ(metadata.at("rightWorldFromCamera").at(3), nlohmann::json::array({.12, 0., 0., 1.}));
  auto wrongTick = right;
  ++wrongTick.tick;
  EXPECT_THROW((void)encodeStereoCorrespondenceFrame(planes, 3, 1, left, wrongTick), std::invalid_argument);
  planes.left.status[1] = valid;
  EXPECT_THROW((void)encodeStereoCorrespondenceFrame(planes, 3, 1, left, right), std::invalid_argument);
}

TEST(SensorCameraDataset, OpticalFlowRetainsExactInstanceIdsFromIdealSurfaces) {
  const std::array<SceneDataCapturePixel, 3> input{{
      {.depth = 2.25f, .objectId = bim | 2}, {.depth = 0, .objectId = 0}, {.depth = 3.5f, .objectId = bim | 1}}};
  const std::array labels{BimSensorLabel{0xf1234567u, 42}, BimSensorLabel{3, 15}};
  const auto bimSamples = captureOpticalFlowSurfaces(input, labels);
  ASSERT_EQ(bimSamples.size(), 3u);
  EXPECT_FLOAT_EQ(bimSamples[0].axialDepthMeters, 2.25f);
  EXPECT_EQ(bimSamples[0].instanceId, 3u);
  EXPECT_EQ(bimSamples[1].instanceId, 0u);
  EXPECT_EQ(bimSamples[2].instanceId, 0xf1234567u);

  auto gltfInput = input;
  gltfInput[0].objectId = 2;
  gltfInput[2].objectId = 1;
  const std::array gltfLabels{GltfSensorObjectLabel{17, 7}, GltfSensorObjectLabel{}};
  const auto gltfSamples = captureOpticalFlowSurfaces(gltfInput, gltfLabels);
  ASSERT_EQ(gltfSamples.size(), 3u);
  EXPECT_FLOAT_EQ(gltfSamples[0].axialDepthMeters, 2.25f);
  EXPECT_EQ(gltfSamples[0].instanceId, 0u);
  EXPECT_EQ(gltfSamples[2].instanceId, 17u);
}

TEST(SensorCameraDataset, OpticalFlowExrPreservesTwoSignedAxesAndExactVisibilityCodes) {
  const auto code = [](OpticalFlowStatus status) { return static_cast<uint32_t>(status); };
  const auto valid = code(OpticalFlowStatus::Valid);
  const auto occluded = code(OpticalFlowStatus::Occluded);
  const auto background = code(OpticalFlowStatus::Background);
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  OpticalFlow vectors{{{0.f, nan, 2.5f}, {0.f, nan, -1.25f}, {valid, occluded, valid}},
                      {{-2.5f, nan, 0.f}, {1.25f, nan, 0.f}, {valid, background, valid}}};
  const SensorCameraFrame from{.tick = 12, .seconds = .2, .sampleIndex = 2};
  SensorCameraFrame to{.tick = 18, .seconds = .3, .sampleIndex = 3};
  to.worldFromCamera[3] = {0.005, -0.02, .25, 1.};
  const auto settings = camera(3, 1);
  const auto encoded = encodeOpticalFlowFrame(vectors, settings, from, to);
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  EXPECT_EQ(image.header.num_channels, 6);
  EXPECT_FLOAT_EQ(image.floats("ForwardU")[0], 0);
  EXPECT_FLOAT_EQ(image.floats("ForwardV")[0], 0);
  EXPECT_EQ(image.integers("ForwardStatus")[0], valid);
  EXPECT_FLOAT_EQ(image.floats("ForwardU")[2], 2.5f);
  EXPECT_FLOAT_EQ(image.floats("ForwardV")[2], -1.25f);
  EXPECT_FLOAT_EQ(image.floats("BackwardU")[0], -2.5f);
  EXPECT_FLOAT_EQ(image.floats("BackwardV")[0], 1.25f);
  EXPECT_TRUE(std::isnan(image.floats("ForwardU")[1]));
  EXPECT_TRUE(std::isnan(image.floats("BackwardV")[1]));
  EXPECT_EQ(image.integers("ForwardStatus")[1], occluded);
  EXPECT_EQ(image.integers("BackwardStatus")[1], background);
  const auto metadata = nlohmann::json::parse(encoded.metadataJson);
  EXPECT_EQ(metadata.at("schema"), "container.optical-flow-pair");
  EXPECT_EQ(metadata.at("pairIndex"), 2);
  EXPECT_EQ(metadata.at("from").at("tick"), 12);
  EXPECT_EQ(metadata.at("to").at("tick"), 18);
  EXPECT_EQ(metadata.at("deltaTicks"), 6);
  EXPECT_DOUBLE_EQ(metadata.at("deltaSeconds").get<double>(), .1);
  EXPECT_EQ(metadata.at("to").at("worldFromCamera").at(3), nlohmann::json::array({.005, -.02, .25, 1.}));
  EXPECT_EQ(metadata.at("intrinsics").at("width"), 3);
  auto missingSample = to;
  ++missingSample.sampleIndex;
  EXPECT_THROW((void)encodeOpticalFlowFrame(vectors, settings, from, missingSample), std::invalid_argument);
  vectors.backward.vPixels[1] = 0;
  EXPECT_THROW((void)encodeOpticalFlowFrame(vectors, settings, from, to), std::invalid_argument);
}

TEST(SensorCameraDataset, InverseLensPullUsesBilinearRgbAndOneNearestDepthLabelCoordinate) {
  auto settings = camera(3, 1);
  settings.distortion = SensorCameraDistortion{.k1 = 1};
  const std::array<float, 12> rgba{0, 0, 0, 1, 10, 20, 30, 1, 20, 40, 60, 1};
  const auto pixels = surfaces({1, 2, 3});
  const std::array labels{BimSensorLabel{11, 21}, BimSensorLabel{12, 22}, BimSensorLabel{13, 23}};
  const auto encoded = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  // At output x=2.5, distorted normalized x=2; ideal x=1 solves x+x^3=2.
  EXPECT_NEAR(image.floats("R")[2], 10, 1e-5);
  EXPECT_NEAR(image.floats("G")[2], 20, 1e-5);
  EXPECT_NEAR(image.floats("B")[2], 30, 1e-5);
  EXPECT_FLOAT_EQ(image.floats("Z")[2], 2);
  EXPECT_EQ(image.integers("InstanceID")[2], 12u);
  EXPECT_EQ(image.integers("SemanticID")[2], 22u);
  // The middle output solves x+x^3=1; it mixes RGB but selects source pixel1.
  EXPECT_NEAR(image.floats("R")[1], 6.823278038280193, 1e-5);
  EXPECT_FLOAT_EQ(image.floats("Z")[1], 2);
  EXPECT_EQ(image.integers("InstanceID")[1], 12u);
}

TEST(SensorCameraDataset, ZeroDistortionIsExactAndFoldedUnmappedRegionsAreFullyZero) {
  auto settings = camera(3, 1);
  const std::array<float, 12> rgba{1, 2, 3, 1, 4, 5, 6, 1, 7, 8, 9, 1};
  const auto pixels = surfaces({1, 2, 3});
  const std::array labels{BimSensorLabel{1, 1}, BimSensorLabel{2, 2}, BimSensorLabel{3, 3}};
  const auto ideal = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  settings.distortion = SensorCameraDistortion{};
  const auto identity = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  EXPECT_EQ(ideal.exrBytes(), identity.exrBytes());
  settings.distortion->k1 = -1;
  const auto folded = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  Decoded image;
  ASSERT_NO_THROW(image.read(folded));
  for (size_t pixel : {1u, 2u}) {
    for (const auto channel : {"R", "G", "B", "Z"}) EXPECT_FLOAT_EQ(image.floats(channel)[pixel], 0);
    EXPECT_EQ(image.integers("InstanceID")[pixel], 0u);
    EXPECT_EQ(image.integers("SemanticID")[pixel], 0u);
  }
  EXPECT_EQ(nlohmann::json::parse(folded.metadataJson).at("unmappedPixelCount"), 2);
}

TEST(SensorCameraDataset, RangeInvalidationZerosDepthAndLabelsWhileRetainingRgb) {
  const auto settings = camera(3, 1);
  const std::array<float, 12> rgba{1, 2, 3, 1, 4, 5, 6, 1, 7, 8, 9, 1};
  const auto pixels = surfaces({.05f, 20, 3});
  const std::array labels{BimSensorLabel{1, 1}, BimSensorLabel{2, 2}, BimSensorLabel{3, 3}};
  const auto encoded = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  for (size_t pixel : {0u, 1u}) {
    EXPECT_FLOAT_EQ(image.floats("R")[pixel], rgba[4 * pixel]);
    EXPECT_FLOAT_EQ(image.floats("Z")[pixel], 0);
    EXPECT_EQ(image.integers("InstanceID")[pixel], 0u);
    EXPECT_EQ(image.integers("SemanticID")[pixel], 0u);
  }
  EXPECT_FLOAT_EQ(image.floats("Z")[2], 3);
  EXPECT_EQ(nlohmann::json::parse(encoded.metadataJson).at("rangeRejectedPixelCount"), 2);
}

TEST(SensorCameraDataset, SeededDepthNoiseReplaysPerPixelAndSampleWithoutChangingValidLabels) {
  auto settings = camera(4, 1);
  settings.depthNoiseStdDevMeters = .1;
  settings.depthNoiseSeed = 17;
  const std::array<float, 16> rgba{};
  const std::array<SceneDataCapturePixel, 4> pixels{{
      {2, 0, 0, 0, bim | 1}, {2, 0, 0, 0, bim | 1},
      {2, 0, 0, 0, bim | 1}, {2, 0, 0, 0, bim | 1}}};
  const std::array labels{BimSensorLabel{123, 456}};
  const auto first = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  const auto repeated = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  EXPECT_EQ(first.exrBytes(), repeated.exrBytes());
  EXPECT_EQ(first.metadataJson, repeated.metadataJson);
  const auto next = encodeSensorCameraFrame(rgba, pixels, labels, settings, {.sampleIndex = 1});
  EXPECT_NE(first.exrBytes(), next.exrBytes());
  ++settings.depthNoiseSeed;
  EXPECT_NE(first.exrBytes(), encodeSensorCameraFrame(rgba, pixels, labels, settings, {}).exrBytes());
  Decoded image;
  ASSERT_NO_THROW(image.read(first));
  for (size_t pixel = 0; pixel < 4; ++pixel) {
    EXPECT_GT(image.floats("Z")[pixel], .1f);
    EXPECT_LT(image.floats("Z")[pixel], 10.f);
    EXPECT_EQ(image.integers("InstanceID")[pixel], 123u);
    EXPECT_EQ(image.integers("SemanticID")[pixel], 456u);
  }
  settings.depthNoiseStdDevMeters = 1e6;
  const auto invalid = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  Decoded clipped;
  ASSERT_NO_THROW(clipped.read(invalid));
  EXPECT_GT(nlohmann::json::parse(invalid.metadataJson).at("rangeRejectedPixelCount"), 0);
  for (size_t pixel = 0; pixel < 4; ++pixel)
    if (clipped.floats("Z")[pixel] == 0) {
      EXPECT_EQ(clipped.integers("InstanceID")[pixel], 0u);
      EXPECT_EQ(clipped.integers("SemanticID")[pixel], 0u);
    }
}

TEST(SensorCameraDataset, DepthDropoutPreservesIdealDepthAndExactLabels) {
  auto settings = camera(4, 1);
  settings.depthDropoutProbability = 1;
  settings.depthNoiseStdDevMeters = 1e6;
  const std::array<float, 16> rgba{1, 2, 3, 1, 4, 5, 6, 1, 7, 8, 9, 1, 10, 11, 12, 1};
  auto pixels = surfaces({1, 2, .05f, 4});
  pixels[3].objectId = 0;
  const std::array labels{BimSensorLabel{101, 11}, BimSensorLabel{102, 12}, BimSensorLabel{103, 13}};
  const auto encoded = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  ASSERT_EQ(image.header.num_channels, 7);
  const std::array<float, 4> expectedDepth{1, 2, 0, 0};
  const std::array<uint32_t, 4> expectedInstances{101, 102, 0, 0};
  const std::array<uint32_t, 4> expectedSemantics{11, 12, 0, 0};
  for (size_t pixel = 0; pixel < expectedDepth.size(); ++pixel) {
    EXPECT_FLOAT_EQ(image.floats("Z")[pixel], 0);
    EXPECT_FLOAT_EQ(image.floats("GroundTruthZ")[pixel], expectedDepth[pixel]);
    EXPECT_FLOAT_EQ(image.floats("R")[pixel], rgba[4 * pixel]);
    EXPECT_EQ(image.integers("InstanceID")[pixel], expectedInstances[pixel]);
    EXPECT_EQ(image.integers("SemanticID")[pixel], expectedSemantics[pixel]);
  }
  const auto metadata = nlohmann::json::parse(encoded.metadataJson);
  EXPECT_TRUE(metadata.at("channels").contains("GroundTruthZ"));
  EXPECT_EQ(metadata.at("depthNoise").at("dropoutProbability"), 1);
  EXPECT_EQ(metadata.at("depthDroppedPixelCount"), 2);
  EXPECT_EQ(metadata.at("rangeRejectedPixelCount"), 1);
}

TEST(SensorCameraDataset, ObservationEffectsReplayAndKeepTheirRandomStreamsIndependent) {
  constexpr size_t count = 32;
  auto settings = camera(static_cast<uint32_t>(count), 1);
  settings.depthNoiseStdDevMeters = .1;
  settings.depthNoiseSeed = 72;
  std::array<float, 4 * count> rgba;
  rgba.fill(3.f);
  std::array<SceneDataCapturePixel, count> pixels;
  pixels.fill({.depth = 2, .objectId = bim | 1});
  const std::array labels{BimSensorLabel{123, 456}};
  const auto clean = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  settings.rgbNoiseSeed = 72;
  EXPECT_EQ(encodeSensorCameraFrame(rgba, pixels, labels, settings, {}).exrBytes(), clean.exrBytes());

  settings.rgbNoiseStdDevLinear = .05;
  settings.depthDropoutProbability = .35;
  const auto first = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  const auto repeat = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  EXPECT_EQ(first.exrBytes(), repeat.exrBytes());
  EXPECT_EQ(first.metadataJson, repeat.metadataJson);
  const auto next = encodeSensorCameraFrame(rgba, pixels, labels, settings, {.sampleIndex = 1});
  ++settings.rgbNoiseSeed;
  const auto changedRgb = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  ++settings.depthNoiseSeed;
  const auto changedDepth = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});

  Decoded baseline, image, nextImage, differentRgb, differentDepth;
  ASSERT_NO_THROW(baseline.read(clean));
  ASSERT_NO_THROW(image.read(first));
  ASSERT_NO_THROW(nextImage.read(next));
  ASSERT_NO_THROW(differentRgb.read(changedRgb));
  ASSERT_NO_THROW(differentDepth.read(changedDepth));
  const auto plane = [](const Decoded& decoded, const char* channel) {
    return std::span(decoded.floats(channel), count);
  };
  const auto z = plane(image, "Z");
  const auto r = plane(image, "R");
  EXPECT_FALSE(std::ranges::equal(r, plane(image, "G")));
  EXPECT_FALSE(std::ranges::equal(r, plane(image, "B")));
  EXPECT_FALSE(std::ranges::equal(r, plane(baseline, "R")));
  EXPECT_FALSE(std::ranges::equal(r, plane(nextImage, "R")));
  EXPECT_FALSE(std::ranges::equal(z, plane(nextImage, "Z")));
  EXPECT_FALSE(std::ranges::equal(r, plane(differentRgb, "R")));
  EXPECT_TRUE(std::ranges::equal(z, plane(differentRgb, "Z")));
  EXPECT_TRUE(std::ranges::equal(plane(differentRgb, "R"), plane(differentDepth, "R")));
  EXPECT_FALSE(std::ranges::equal(z, plane(differentDepth, "Z")));
  size_t dropped = 0;
  for (size_t pixel = 0; pixel < count; ++pixel) {
    EXPECT_FLOAT_EQ(image.floats("GroundTruthZ")[pixel], 2);
    EXPECT_EQ(image.integers("InstanceID")[pixel], 123u);
    EXPECT_EQ(image.integers("SemanticID")[pixel], 456u);
    if (z[pixel] == 0) ++dropped;
    else EXPECT_FLOAT_EQ(z[pixel], baseline.floats("Z")[pixel]);
  }
  EXPECT_GT(dropped, 0u);
  EXPECT_LT(dropped, count);
}

TEST(SensorCameraDataset, AppearancePreservesGroundTruthForRejectedNoisyDepth) {
  auto settings = camera(3, 1);
  settings.appearance = SensorAppearanceSettings{.seed = 35, .materialVariation = .75};
  settings.depthNoiseStdDevMeters = 1e6;
  const std::array<float, 12> rgba{};
  const auto pixels = surfaces({1, 2, 3});
  const std::array labels{BimSensorLabel{1, 1}, BimSensorLabel{2, 2}, BimSensorLabel{3, 3}};
  const auto encoded = encodeSensorCameraFrame(rgba, pixels, labels, settings, {});
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  const auto metadata = nlohmann::json::parse(encoded.metadataJson);
  EXPECT_GT(metadata.at("rangeRejectedPixelCount"), 0);
  EXPECT_EQ(metadata.at("appearance").at("seed"), 35);
  for (uint32_t pixel = 0; pixel < pixels.size(); ++pixel) {
    EXPECT_FLOAT_EQ(image.floats("GroundTruthZ")[pixel], pixels[pixel].depth);
    EXPECT_EQ(image.integers("InstanceID")[pixel], pixel + 1);
    EXPECT_EQ(image.integers("SemanticID")[pixel], pixel + 1);
  }
}

TEST(SensorCameraDataset, RejectsMisalignedNonfiniteOrUnlabelledForegroundBeforePublishingBytes) {
  const auto settings = camera(1, 1);
  std::array<float, 4> rgba{1, 2, 3, 1};
  auto pixels = surfaces({2});
  std::array labels{BimSensorLabel{1, 1}};
  EXPECT_THROW((void)encodeSensorCameraFrame(std::span(rgba).first(3), pixels, labels, settings, {}), std::invalid_argument);
  EXPECT_THROW((void)encodeSensorCameraFrame(rgba, {}, labels, settings, {}), std::invalid_argument);
  for (const auto badId : {1u, bim, bim | 2u, bim | container::gpu::kPickIdLightMask | 1u}) {
    pixels[0].objectId = badId;
    EXPECT_THROW((void)encodeSensorCameraFrame(rgba, pixels, labels, settings, {}), std::invalid_argument);
  }
  pixels[0].objectId = bim | 1;
  labels[0] = {0, 1};
  EXPECT_THROW((void)encodeSensorCameraFrame(rgba, pixels, labels, settings, {}), std::invalid_argument);
  labels[0] = {1, 0};
  EXPECT_THROW((void)encodeSensorCameraFrame(rgba, pixels, labels, settings, {}), std::invalid_argument);
  labels[0] = {1, 1};
  rgba[0] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_THROW((void)encodeSensorCameraFrame(rgba, pixels, labels, settings, {}), std::invalid_argument);
  rgba[0] = 1;
  pixels[0].depth = std::numeric_limits<float>::infinity();
  EXPECT_THROW((void)encodeSensorCameraFrame(rgba, pixels, labels, settings, {}), std::invalid_argument);
  pixels[0].depth = 2;
  SensorCameraFrame scaled;
  scaled.worldFromCamera[0][0] = 2;
  EXPECT_THROW((void)encodeSensorCameraFrame(rgba, pixels, labels, settings, scaled), std::invalid_argument);
}

TEST(SensorCameraDataset, GltfFramesRoundTripExactUintLabelsAndRep103ShadingNormals) {
  const auto settings = camera(5, 1);
  SensorCameraFrame frame{.tick = 45, .seconds = .75, .sampleIndex = 3};
  frame.worldFromCamera[3] = {10, -20, 30, 1};
  const std::array<float, 20> rgba{
      .5f, .25f, .75f, 1, 2, 3, 4, 1, 10, 16, 8, 1, 4, 8, 16, 1, 11, 12, 13, 1};
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  const std::array<SceneDataCapturePixel, 5> pixels{{
      {nan, nan, nan, nan, 0}, {2.25f, 1, 0, 0, 1}, {3.5f, 0, 1, 0, 2},
      {4.75f, 0, 0, 1, 3}, {.05f, 0, 0, 1, 1}}};
  const std::array labels{GltfSensorObjectLabel{0xf1234567u, 0xe2345678u},
                         GltfSensorObjectLabel{}, GltfSensorObjectLabel{0x01000001u, 0xe2345678u}};
  const auto encoded = encodeGltfSensorCameraFrame(rgba, pixels, labels, settings, frame, true);
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  EXPECT_EQ(image.image.width, 5);
  EXPECT_EQ(image.header.num_channels, 9);
  const std::array<float, 5> depth{0, 2.25f, 3.5f, 4.75f, 0};
  const std::array<uint32_t, 5> instances{0, 0xf1234567u, 0, 0x01000001u, 0};
  const std::array<uint32_t, 5> classes{0, 0xe2345678u, 0, 0xe2345678u, 0};
  const std::array<std::array<float, 3>, 5> normals{{
      {0, 0, 0}, {0, -1, 0}, {0, 0, 1}, {-1, 0, 0}, {0, 0, 0}}};
  for (size_t pixel = 0; pixel < pixels.size(); ++pixel) {
    EXPECT_FLOAT_EQ(image.floats("R")[pixel], rgba[4 * pixel]);
    EXPECT_FLOAT_EQ(image.floats("G")[pixel], rgba[4 * pixel + 1]);
    EXPECT_FLOAT_EQ(image.floats("B")[pixel], rgba[4 * pixel + 2]);
    EXPECT_FLOAT_EQ(image.floats("Z")[pixel], depth[pixel]);
    EXPECT_EQ(image.integers("InstanceID")[pixel], instances[pixel]);
    EXPECT_EQ(image.integers("ClassID")[pixel], classes[pixel]);
    EXPECT_FLOAT_EQ(image.floats("N.X")[pixel], normals[pixel][0]);
    EXPECT_FLOAT_EQ(image.floats("N.Y")[pixel], normals[pixel][1]);
    EXPECT_FLOAT_EQ(image.floats("N.Z")[pixel], normals[pixel][2]);
  }
  const auto metadata = nlohmann::json::parse(encoded.metadataJson);
  EXPECT_EQ(metadata.at("schema"), "container.sensor-camera-frame");
  EXPECT_EQ(metadata.at("version"), 2);
  EXPECT_EQ(metadata.at("sourceKind"), "gltf");
  EXPECT_EQ(metadata.at("worldFromCamera").at(3), nlohmann::json::array({10., -20., 30., 1.}));
  EXPECT_EQ(metadata.at("normalSpace"), "REP-103 world");
  EXPECT_EQ(metadata.at("normalValidity"), "Nonzero Z");
  EXPECT_EQ(metadata.at("backgroundId"), 0);
  EXPECT_EQ(metadata.at("channels").at("ClassID"), "UINT");
  EXPECT_FALSE(metadata.at("channels").contains("SemanticID"));
  EXPECT_EQ(metadata.at("rangeRejectedPixelCount"), 1);

  const auto withoutNormals = encodeGltfSensorCameraFrame(rgba, pixels, labels, settings, frame, false);
  Decoded plain;
  ASSERT_NO_THROW(plain.read(withoutNormals));
  EXPECT_EQ(plain.header.num_channels, 6);
  EXPECT_EQ(plain.integers("ClassID")[1], 0xe2345678u);
  const auto plainMetadata = nlohmann::json::parse(withoutNormals.metadataJson);
  EXPECT_FALSE(plainMetadata.contains("normalSpace"));
  EXPECT_FALSE(plainMetadata.at("channels").contains("N.X"));
}

TEST(SensorCameraDataset, GltfLensPullKeepsNormalsAndLabelsAlignedWithIdealDepthAfterDropout) {
  auto settings = camera(3, 1);
  settings.distortion = SensorCameraDistortion{.k1 = 1};
  settings.depthDropoutProbability = 1;
  const std::array<float, 12> rgba{0, 0, 0, 1, 10, 20, 30, 1, 20, 40, 60, 1};
  const std::array<SceneDataCapturePixel, 3> pixels{{{1, 1, 0, 0, 1}, {2, 0, 1, 0, 2}, {3, 0, 0, 1, 3}}};
  const std::array labels{GltfSensorObjectLabel{11, 21}, GltfSensorObjectLabel{12, 22}, GltfSensorObjectLabel{13, 23}};
  const auto encoded = encodeGltfSensorCameraFrame(rgba, pixels, labels, settings, {}, true);
  Decoded image;
  ASSERT_NO_THROW(image.read(encoded));
  EXPECT_EQ(image.header.num_channels, 10);
  // For output pixel 1, the inverse lens mixes RGB while the nearest surface is pixel 1.
  EXPECT_NEAR(image.floats("R")[1], 6.823278038280193, 1e-5);
  EXPECT_EQ(nlohmann::json::parse(encoded.metadataJson).at("normalValidity"), "Nonzero GroundTruthZ");
  for (const auto pixel : {1u, 2u}) {
    EXPECT_FLOAT_EQ(image.floats("Z")[pixel], 0);
    EXPECT_FLOAT_EQ(image.floats("GroundTruthZ")[pixel], 2);
    EXPECT_FLOAT_EQ(image.floats("N.X")[pixel], 0);
    EXPECT_FLOAT_EQ(image.floats("N.Y")[pixel], 0);
    EXPECT_FLOAT_EQ(image.floats("N.Z")[pixel], 1);
    EXPECT_EQ(image.integers("InstanceID")[pixel], 12u);
    EXPECT_EQ(image.integers("ClassID")[pixel], 22u);
  }
}

TEST(SensorCameraDataset, GltfRejectsInvalidPickIdsPartialLabelsAndNonfiniteRequestedNormals) {
  const auto settings = camera(1, 1);
  const std::array<float, 4> rgba{};
  std::array<SceneDataCapturePixel, 1> pixels{{{2, 0, 1, 0, 1}}};
  std::array labels{GltfSensorObjectLabel{1, 1}};
  const auto encode = [&](bool includeNormals) {
    (void)encodeGltfSensorCameraFrame(rgba, pixels, labels, settings, {}, includeNormals);
  };
  for (const auto badId : {2u, bim | 1, container::gpu::kPickIdLightMask | 1}) {
    pixels[0].objectId = badId;
    EXPECT_THROW(encode(true), std::invalid_argument);
  }
  pixels[0].objectId = 1;
  for (const auto partial : {GltfSensorObjectLabel{0, 1}, GltfSensorObjectLabel{1, 0}}) {
    labels[0] = partial;
    EXPECT_THROW(encode(false), std::invalid_argument);
  }
  labels[0] = {};
  pixels[0].normalX = std::numeric_limits<float>::infinity();
  EXPECT_THROW(encode(true), std::invalid_argument);
  EXPECT_NO_THROW(encode(false));
}

} // namespace
