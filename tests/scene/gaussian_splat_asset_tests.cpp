#include "Container/scene/GaussianSplatAsset.h"
#include "Container/scene/GaussianSplatLayout.h"
#include "Container/geometry/GltfModelLoader.h"

#include <gtest/gtest.h>
#include <tiny_gltf.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace container::scene {
namespace {

TEST(GaussianSplatLayoutTest, UsesSeparateDeviceBuffersForLargeMixedFields) {
  GaussianSplatBufferLayout layout;
  constexpr auto maxBufferBytes = 12'000'000ull * 48;
  layout.append(8'736'795, 1, false, maxBufferBytes);
  EXPECT_EQ(layout.splatBytes + layout.appearanceBytes, 524'207'700u);
  layout.append(3'263'205, 4, true, maxBufferBytes);
  EXPECT_EQ(layout.splatBytes, maxBufferBytes);
  EXPECT_EQ(layout.appearanceBytes, 8'736'795u * 12 + 3'263'205u * 80);
  EXPECT_THROW(layout.append(1, 1, false, maxBufferBytes), std::runtime_error);
  EXPECT_EQ(layout.splatBytes, maxBufferBytes);
}

TEST(GaussianSplatLayoutTest, ChecksAppearanceCapacityAndArithmeticBeforePacking) {
  GaussianSplatBufferLayout layout;
  constexpr size_t stride = 16 * 3 * sizeof(float) + kGaussianSplatMaterialFloatCount * sizeof(float);
  layout.append(1, 16, true, stride);
  EXPECT_THROW(layout.append(1, 1, false, stride), std::runtime_error);
  EXPECT_THROW(layout.append(std::numeric_limits<size_t>::max(), 16, true, UINT64_MAX), std::runtime_error);
  EXPECT_THROW(layout.append(1, 0, false, UINT64_MAX), std::invalid_argument);
  EXPECT_EQ(layout.appearanceBytes, stride);
  EXPECT_EQ(gaussianSplatDrawCapacity(16, true, 3 * stride - 1), 2u);
  EXPECT_EQ(gaussianSplatDrawCapacity(1, false, 48 * 3), 3u);
  EXPECT_LE(gaussianSplatDrawCapacity(16, true, UINT32_MAX) * stride, static_cast<size_t>(INT32_MAX));
}

TEST(GaussianSplatLayoutTest, DenseOitUsesBoundedWindowsAndHonorsSampleCount) {
  EXPECT_EQ(gaussianSplatOitRows(1'174'405, 640, 360, 1, 64), UINT32_MAX);
  EXPECT_EQ(gaussianSplatOitRows(1'174'406, 640, 360, 1, 64), 360u);
  EXPECT_EQ(gaussianSplatOitRows(3'174'295, 640, 360, 1, 64), 360u);
  EXPECT_EQ(gaussianSplatOitRows(8'736'795, 640, 360, 1, 64), 241u);
  EXPECT_EQ(gaussianSplatOitRows(8'736'795, 3840, 2160, 8, 64), 30u);
  EXPECT_EQ(gaussianSplatOitRows(UINT64_MAX, 640, 360, 1, 64), 0u);
  EXPECT_EQ(gaussianSplatOitRows(1, 0, 360, 1, 64), 0u);
  EXPECT_EQ(gaussianSplatOitRows(1, 640, 360, 0, 64), 0u);
}

TEST(GaussianSplatLayoutTest, MixedOitReservationsCannotWrapACounter) {
  constexpr uint64_t stripes = 64;
  constexpr uint64_t saturated = UINT32_MAX / stripes + 2;
  for (const uint32_t samples : {1u, 2u, 4u, 8u, 16u, 32u, 64u}) {
    for (const uint32_t count : {1u, 16'384u, 3'174'295u, 8'736'795u, UINT32_MAX}) {
      constexpr uint32_t width = 1921, height = 1080;
      const auto rows = gaussianSplatOitRows(count, width, height, samples, stripes);
      const auto perStripe = rows == UINT32_MAX ? (width + stripes - 1) / stripes * height : 2ull * rows;
      EXPECT_LE(saturated + perStripe * count * samples, UINT32_MAX);
    }
  }
}

class GaussianSplatPlyTest : public testing::Test {
protected:
  void SetUp() override {
    static std::atomic_uint64_t serial{};
    path_ = std::filesystem::temp_directory_path() /
        ("container-gaussian-splats-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         "-" + std::to_string(++serial) + ".ply");
  }

  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  void write(bool ascii, size_t vertexCount = 1, size_t higherCoefficients = 45,
             std::string_view comment = "Graphdeco fixture",
             std::span<const std::pair<std::string, float>> extraProperties = {}) {
    std::vector<std::pair<std::string, float>> properties{
        {"z", 30.0f}, {"y", 20.0f}, {"x", 10.0f}, {"nx", 0.0f},
        {"rot_0", 0.70710678f}, {"rot_1", 0.0f}, {"rot_2", 0.0f}, {"rot_3", 0.70710678f},
        {"scale_0", 0.0f}, {"scale_1", std::log(2.0f)}, {"scale_2", std::log(3.0f)},
        {"opacity", std::log(3.0f)}, {"f_dc_0", 0.2f}, {"f_dc_1", 0.3f}, {"f_dc_2", 0.4f}};
    for (size_t i = 0; i < higherCoefficients; ++i)
      properties.emplace_back("f_rest_" + std::to_string(i), static_cast<float>(i + 1));
    properties.insert(properties.end(), extraProperties.begin(), extraProperties.end());
    std::ofstream file(path_, std::ios::binary);
    ASSERT_TRUE(file);
    file << "ply\r\nformat " << (ascii ? "ascii" : "binary_little_endian") << " 1.0\r\n"
         << "comment " << comment << "\r\nelement vertex " << vertexCount << "\r\n";
    for (const auto& property : properties)
      file << "property float " << property.first << "\r\n";
    file << "element face 0\r\nproperty list uchar int vertex_indices\r\nend_header\r\n";
    file.precision(std::numeric_limits<float>::max_digits10);
    for (const auto& property : properties) {
      if (ascii) {
        file << property.second << ' ';
      } else {
        const uint32_t bits = std::bit_cast<uint32_t>(property.second);
        for (size_t byte = 0; byte < sizeof(bits); ++byte)
          file.put(static_cast<char>((bits >> (byte * 8)) & 0xffu));
      }
    }
  }

  std::filesystem::path path_;
};

TEST_F(GaussianSplatPlyTest, ReadsGraphdecoActivationsAndHarmonicOrderInBothFormats) {
  for (bool ascii : {false, true}) {
    SCOPED_TRACE(ascii ? "ASCII" : "binary little endian");
    write(ascii);
    const auto asset = loadGaussianSplatPly(path_, 8192);
    ASSERT_EQ(asset.fields.size(), 1);
    EXPECT_EQ(asset.splatCount(), 1);
    EXPECT_EQ(asset.sphericalHarmonicCoefficientCount(), 16);
    const auto& field = asset.fields.front();
    EXPECT_EQ(field.colorSpace, GaussianSplatColorSpace::Srgb);
    EXPECT_EQ(field.sourceMesh, 0);
    EXPECT_EQ(field.sourcePrimitive, 0);
    EXPECT_EQ(field.splats[0].position, glm::vec3(10, 20, 30));
    EXPECT_NEAR(field.splats[0].scale.z, 3.0f, 1e-6f);
    EXPECT_NEAR(field.splats[0].opacity, 0.75f, 1e-6f);
    EXPECT_NEAR(field.splats[0].rotation.w, 0.70710678f, 1e-6f);
    EXPECT_NEAR(field.splats[0].rotation.z, 0.70710678f, 1e-6f);
    EXPECT_EQ(field.coefficients[0], glm::vec3(0.2f, 0.3f, 0.4f));
    EXPECT_EQ(field.coefficients[1], glm::vec3(1, 16, 31));
    EXPECT_EQ(field.coefficients[15], glm::vec3(15, 30, 45));
    ASSERT_TRUE(field.bounds.valid);
    EXPECT_NEAR(field.bounds.min.x, 4.0f, 1e-5f);
    EXPECT_NEAR(field.bounds.min.y, 17.0f, 1e-5f);
    EXPECT_NEAR(field.bounds.max.z, 39.0f, 1e-5f);
  }
}

TEST_F(GaussianSplatPlyTest, RejectsTruncatedPartialOverBudgetAndCancelledInput) {
  write(false, 2);
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192), std::runtime_error);
  write(true, 1, 8);
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192), std::runtime_error);
  write(false, 1, 0);
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 16), std::runtime_error);
  std::stop_source source;
  source.request_stop();
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192, source.get_token()), std::runtime_error);
  EXPECT_EQ(loadGaussianSplatPly(path_, 8192).sphericalHarmonicCoefficientCount(), 1);
}

TEST_F(GaussianSplatPlyTest, ReadsMarkedRelightingMaterialsWithinTheSharedGpuBudget) {
  const std::pair<std::string, float> channels[] = {{"nz", 0.f}, {"albedo_0", .2f}, {"roughness", .55f},
      {"ny", 2.f}, {"albedo_1", .4f}, {"albedo_2", .6f}, {"metallic", .25f}};
  constexpr auto budget = gaussianSplatGpuBytesPerPoint(1, true);
  for (const bool ascii : {false, true}) {
    write(ascii, 1, 0, "VSR_relightable_1", channels);
    EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192, {}, glm::dvec3(0.0), budget - 1), std::runtime_error);
    const auto asset = loadGaussianSplatPly(path_, 8192, {}, glm::dvec3(0.0), budget);
    EXPECT_TRUE(asset.hasRelightableMaterials());
    const auto& field = asset.fields.front();
    ASSERT_EQ(field.materials.size(), 1);
    EXPECT_EQ(field.materials.front().normal, glm::vec3(0, 1, 0));
    EXPECT_EQ(field.materials.front().albedo, glm::vec3(.2f, .4f, .6f));
    EXPECT_FLOAT_EQ(field.materials.front().roughness, .55f);
    EXPECT_FLOAT_EQ(field.materials.front().metallic, .25f);
    EXPECT_EQ(field.coefficients.front(), glm::vec3(.2f, .3f, .4f));
  }
  write(false, 1, 0, "Unmarked capture", channels);
  EXPECT_FALSE(loadGaussianSplatPly(path_, 8192).hasRelightableMaterials());
}

TEST_F(GaussianSplatPlyTest, SceneLoadForwardsIndependentEncodedDecodedAndGpuLimits) {
  write(false, 1, 0);
  constexpr auto decoded = sizeof(GaussianSplatField) + sizeof(GaussianSplat) + sizeof(glm::vec3);
  geometry::gltf::LoadOptions options;
  options.enableGaussianSplats = true;
  options.maxGaussianDecodedBytes = decoded - 1;
  options.maxGaussianGpuBytes = gaussianSplatGpuBytesPerPoint(1);
  const auto utf8 = path_.u8string();
  const std::string path(utf8.begin(), utf8.end());
  EXPECT_THROW((void)geometry::gltf::LoadModelWithSource(path, options), std::runtime_error);
  options.maxGaussianDecodedBytes = decoded;
  ASSERT_EQ(geometry::gltf::LoadModelWithSource(path, options).gaussianSplats->splatCount(), 1);
  options.maxGaussianDecodedBytes = std::numeric_limits<size_t>::max();
  --options.maxGaussianGpuBytes;
  EXPECT_THROW((void)geometry::gltf::LoadModelWithSource(path, options), std::runtime_error);
  ++options.maxGaussianGpuBytes;
  options.maxInputBytes = std::filesystem::file_size(path_) - 1;
  EXPECT_THROW((void)geometry::gltf::LoadModelWithSource(path, options), std::runtime_error);
}

TEST_F(GaussianSplatPlyTest, RejectsIncompleteOrInvalidRelightingMaterials) {
  std::pair<std::string, float> channels[] = {{"nz", 0.f}, {"albedo_0", .2f}, {"roughness", .55f},
      {"ny", 0.f}, {"albedo_1", .4f}, {"albedo_2", .6f}, {"metallic", .25f}};
  write(false, 1, 0, "VSR_relightable_1");
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192), std::runtime_error);
  write(false, 1, 0, "VSR_relightable_1", channels);
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192), std::runtime_error);
  channels[3].second = 1.f;
  channels[6].second = 1.01f;
  write(false, 1, 0, "VSR_relightable_1", channels);
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192), std::runtime_error);
  channels[6].second = 1.f;
  write(false, 1, 0, "VSR_relightable_2", channels);
  EXPECT_THROW((void)loadGaussianSplatPly(path_, 8192), std::runtime_error);
}

TEST_F(GaussianSplatPlyTest, SubtractsDoubleSourceOriginBeforeConvertingPositionsToFloat) {
  const glm::dvec3 origin{450000, 32, 5410000};
  {
    std::ofstream file(path_, std::ios::binary);
    file << "ply\nformat ascii 1.0\nelement vertex 1\n"
         << "property double x\nproperty double y\nproperty double z\n"
         << "property float rot_0\nproperty float rot_1\nproperty float rot_2\nproperty float rot_3\n"
         << "property float scale_0\nproperty float scale_1\nproperty float scale_2\n"
         << "property float opacity\nproperty float f_dc_0\nproperty float f_dc_1\nproperty float f_dc_2\nend_header\n"
         << "450000.0078125 32.125 5409999.9375 1 0 0 0 0 0 0 1 0 0 0\n";
  }
  const auto asset = loadGaussianSplatPly(path_, 8192, {}, origin);
  ASSERT_EQ(asset.splatCount(), 1);
  EXPECT_EQ(asset.fields.front().splats.front().position, glm::vec3(0.0078125f, 0.125f, -0.0625f));
}

TEST_F(GaussianSplatPlyTest, NormalSceneLoaderPublishesOneAuthoredNodeAndNoTriangleMeshes) {
  write(false, 1, 0);
  container::geometry::gltf::LoadOptions options;
  options.enableGaussianSplats = true;
  options.maxInputBytes = 8192;
  const auto utf8 = path_.u8string();
  const auto result = container::geometry::gltf::LoadModelWithSource(
      std::string(utf8.begin(), utf8.end()), options);
  EXPECT_TRUE(result.model.meshes().empty());
  EXPECT_EQ(result.gltfModel.defaultScene, 0);
  ASSERT_EQ(result.gltfModel.nodes.size(), 1);
  ASSERT_EQ(result.gltfModel.scenes.size(), 1);
  EXPECT_EQ(result.gltfModel.scenes[0].nodes, std::vector<int>({0}));
  EXPECT_TRUE(result.gltfModel.meshes.empty());
  EXPECT_EQ(result.gltfModel.nodes[0].mesh, -1);
  ASSERT_TRUE(result.gaussianSplats);
  EXPECT_EQ(result.gaussianSplats->sourceNodeMeshes, std::vector<int>({0}));
  EXPECT_EQ(result.gaussianSplats->splatCount(), 1);
}

template<class T, size_t N>
int addView(tinygltf::Model& model, const std::array<T, N>& data, size_t stride = 0) {
  auto& bytes = model.buffers.front().data;
  while (bytes.size() % 4 != 0)
    bytes.push_back(0);
  tinygltf::BufferView view;
  view.buffer = 0;
  view.byteOffset = bytes.size();
  view.byteLength = N * sizeof(T);
  view.byteStride = stride;
  for (const T component : data) {
    const auto componentBytes = std::bit_cast<std::array<unsigned char, sizeof(T)>>(component);
    bytes.insert(bytes.end(), componentBytes.begin(), componentBytes.end());
  }
  model.bufferViews.push_back(view);
  return static_cast<int>(model.bufferViews.size() - 1);
}

int addAccessor(tinygltf::Model& model, int bufferView, int component, int shape,
                size_t count = 2, bool normalized = false) {
  tinygltf::Accessor accessor;
  accessor.bufferView = bufferView;
  accessor.count = count;
  accessor.type = shape;
  accessor.componentType = component;
  accessor.normalized = normalized;
  model.accessors.push_back(accessor);
  return static_cast<int>(model.accessors.size() - 1);
}

tinygltf::Model gltfFixture() {
  tinygltf::Model model;
  model.buffers.emplace_back();
  model.meshes.resize(2);
  auto& primitive = model.meshes[1].primitives.emplace_back();
  primitive.mode = TINYGLTF_MODE_POINTS;
  primitive.extensions.emplace(std::string(kGaussianSplatGltfExtension),
      tinygltf::Value(tinygltf::Value::Object{
          {"kernel", tinygltf::Value(std::string("ellipse"))},
          {"colorSpace", tinygltf::Value(std::string("lin_rec709_display"))}}));
  const int positions = addAccessor(model,
      addView(model, std::array{1.f, 2.f, 3.f, -99.f, 4.f, 5.f, 6.f, -99.f}, 16),
      TINYGLTF_COMPONENT_TYPE_FLOAT, TINYGLTF_TYPE_VEC3);
  const int sparseIndices = addView(model, std::array<uint8_t, 1>{1});
  const int sparseValues = addView(model, std::array{7.f, 8.f, 9.f});
  auto& sparse = model.accessors[positions].sparse;
  sparse.isSparse = true;
  sparse.count = 1;
  sparse.indices.byteOffset = 0;
  sparse.indices.bufferView = sparseIndices;
  sparse.indices.componentType = TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
  sparse.values.byteOffset = 0;
  sparse.values.bufferView = sparseValues;
  primitive.attributes["POSITION"] = positions;
  primitive.attributes["KHR_gaussian_splatting:SCALE"] = addAccessor(model,
      addView(model, std::array<uint8_t, 6>{1, 2, 3, 3, 2, 1}),
      TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE, TINYGLTF_TYPE_VEC3);
  primitive.attributes["KHR_gaussian_splatting:ROTATION"] = addAccessor(model,
      addView(model, std::array<int8_t, 8>{0, 0, 0, 127, 0, 0, 127, 0}),
      TINYGLTF_COMPONENT_TYPE_BYTE, TINYGLTF_TYPE_VEC4, 2, true);
  primitive.attributes["KHR_gaussian_splatting:OPACITY"] = addAccessor(model,
      addView(model, std::array<uint16_t, 2>{65535, 32768}),
      TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT, TINYGLTF_TYPE_SCALAR, 2, true);
  primitive.attributes["KHR_gaussian_splatting:SH_DEGREE_0_COEF_0"] = addAccessor(model,
      addView(model, std::array{0.f, 0.f, 0.f, 1.f, 2.f, 3.f}),
      TINYGLTF_COMPONENT_TYPE_FLOAT, TINYGLTF_TYPE_VEC3);
  primitive.indices = addAccessor(model, addView(model, std::array<uint8_t, 2>{1, 0}),
      TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE, TINYGLTF_TYPE_SCALAR);
  return model;
}

TEST(GaussianSplatGltfTest, ReadsIndexedNormalizedSparseAndInterleavedPrimitive) {
  const auto model = gltfFixture();
  const auto asset = loadGaussianSplatGltf(model);
  ASSERT_EQ(asset.fields.size(), 1);
  const auto& field = asset.fields.front();
  EXPECT_EQ(field.sourceMesh, 1);
  EXPECT_EQ(field.sourcePrimitive, 0);
  EXPECT_EQ(field.colorSpace, GaussianSplatColorSpace::Linear);
  EXPECT_EQ(field.coefficientCount, 1);
  ASSERT_EQ(field.splats.size(), 2);
  EXPECT_EQ(field.splats[0].position, glm::vec3(7, 8, 9));
  EXPECT_EQ(field.splats[0].scale, glm::vec3(3, 2, 1));
  EXPECT_NEAR(field.splats[0].opacity, 32768.0f / 65535.0f, 1e-6f);
  EXPECT_EQ(field.splats[0].rotation.z, 1.0f);
  EXPECT_EQ(field.splats[0].rotation.w, 0.0f);
  EXPECT_EQ(field.splats[1].position, glm::vec3(1, 2, 3));
  EXPECT_EQ(field.coefficients[0], glm::vec3(1, 2, 3));
  EXPECT_EQ(field.coefficients[1], glm::vec3(0));
}

TEST(GaussianSplatGltfTest, RejectsPartialHarmonicsInvalidStorageAndUnknownKernel) {
  auto model = gltfFixture();
  auto& primitive = model.meshes[1].primitives.front();
  const int coefficient = primitive.attributes.at("KHR_gaussian_splatting:SH_DEGREE_0_COEF_0");
  primitive.attributes["KHR_gaussian_splatting:SH_DEGREE_1_COEF_2"] = coefficient;
  EXPECT_THROW((void)loadGaussianSplatGltf(model), std::runtime_error);
  primitive.attributes.erase("KHR_gaussian_splatting:SH_DEGREE_1_COEF_2");
  auto& view = model.bufferViews[model.accessors[coefficient].bufferView];
  const auto length = view.byteLength;
  view.byteLength = 1;
  EXPECT_THROW((void)loadGaussianSplatGltf(model), std::runtime_error);
  view.byteLength = length;
  auto& extension = primitive.extensions.at(std::string(kGaussianSplatGltfExtension));
  extension.Get<tinygltf::Value::Object>()["kernel"] = tinygltf::Value(std::string("custom"));
  EXPECT_THROW((void)loadGaussianSplatGltf(model), std::runtime_error);
  primitive.extensions.clear();
  EXPECT_TRUE(loadGaussianSplatGltf(model).fields.empty());
}

TEST(GaussianSplatGltfTest, AggregatesCpuAndGpuLimitsAcrossPrimitives) {
  auto model = gltfFixture();
  auto& primitives = model.meshes[1].primitives;
  primitives.push_back(primitives.front());
  constexpr auto gpu = 4 * gaussianSplatGpuBytesPerPoint(1);
  constexpr auto decoded = 2 * sizeof(GaussianSplatField) + 4 * (sizeof(GaussianSplat) + sizeof(glm::vec3));
  EXPECT_THROW((void)loadGaussianSplatGltf(model, {}, gpu, decoded - 1), std::runtime_error);
  EXPECT_THROW((void)loadGaussianSplatGltf(model, {}, gpu - 1, decoded), std::runtime_error);
  EXPECT_EQ(loadGaussianSplatGltf(model, {}, gpu, decoded).splatCount(), 4);
}

} // namespace
} // namespace container::scene
