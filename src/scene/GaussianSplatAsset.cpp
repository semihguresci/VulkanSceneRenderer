#include "Container/scene/GaussianSplatAsset.h"

#include "GaussianSplatBounds.h"

#include <tiny_gltf.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace container::scene {
namespace {

constexpr std::string_view kHarmonicAttribute = "KHR_gaussian_splatting:SH_DEGREE_";
constexpr uint32_t kMaximumCoefficients = 16;
constexpr size_t kMaximumDecodedBytes = 512u * 1024u * 1024u;
constexpr size_t kMaximumPlyProperties = 256;
constexpr size_t kMaximumPlyHeaderBytes = 64u * 1024u;

[[noreturn]] void fail(std::string_view detail) {
  throw std::runtime_error("Gaussian splats: " + std::string(detail));
}

void checkStopped(std::stop_token stop) {
  if (stop.stop_requested())
    fail("import cancelled");
}

void reserveField(GaussianSplatField& field, size_t count, size_t& remainingBytes,
                  size_t& remainingGpuBytes, bool relightable = false) {
  const size_t bytesPerSplat = sizeof(GaussianSplat) +
      static_cast<size_t>(field.coefficientCount) * sizeof(glm::vec3) +
      (relightable ? sizeof(GaussianSplatMaterial) : 0u);
  if (remainingBytes < sizeof(GaussianSplatField) ||
      count > (remainingBytes - sizeof(GaussianSplatField)) / bytesPerSplat)
    fail("decoded splats exceed the 512 MiB import budget");
  const auto gpuBytesPerPoint = gaussianSplatGpuBytesPerPoint(field.coefficientCount, relightable);
  if (count > remainingGpuBytes / gpuBytesPerPoint)
    fail("declared splats exceed the GPU payload budget");
  remainingGpuBytes -= count * gpuBytesPerPoint;
  remainingBytes -= sizeof(GaussianSplatField) + count * bytesPerSplat;
  field.splats.reserve(count);
  field.coefficients.reserve(count * field.coefficientCount);
  if (relightable) field.materials.reserve(count);
}

float checkedFloat(double value) {
  if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
    fail("splat values must be finite 32-bit floats");
  return static_cast<float>(value);
}

glm::quat normalizedRotation(float x, float y, float z, float w,
                             double normTolerance = std::numeric_limits<double>::infinity()) {
  const auto value = glm::dquat{w, x, y, z};
  const double norm = glm::length(value);
  if (!std::isfinite(norm) || norm <= 0.0)
    fail("rotation must have nonzero finite length");
  if (std::abs(norm - 1.0) > normTolerance)
    fail("glTF Gaussian splat rotation must be a unit quaternion");
  return glm::quat(value / norm);
}

void appendSplat(GaussianSplatField& field, const GaussianSplat& splat) {
  if (glm::any(glm::lessThan(splat.scale, glm::vec3(0.0f))) ||
      splat.opacity < 0.0f || splat.opacity > 1.0f)
    fail("scale must be nonnegative and opacity must be in [0, 1]");
  detail::expandGaussianSplatBounds(field.bounds, splat);
  field.splats.push_back(splat);
}

template<class UInt>
UInt readLittleEndian(const unsigned char* bytes) {
  UInt value{};
  for (size_t i = 0; i < sizeof(UInt); ++i)
    value |= static_cast<UInt>(static_cast<UInt>(bytes[i]) << (8u * i));
  return value;
}

enum class Scalar { I8, U8, I16, U16, I32, U32, F32, F64 };

size_t scalarSize(Scalar scalar) {
  switch (scalar) {
  case Scalar::I8:
  case Scalar::U8: return 1;
  case Scalar::I16:
  case Scalar::U16: return 2;
  case Scalar::I32:
  case Scalar::U32:
  case Scalar::F32: return 4;
  case Scalar::F64: return 8;
  }
  return 0;
}

double readScalar(const unsigned char* data, Scalar scalar) {
  switch (scalar) {
  case Scalar::I8: return std::bit_cast<int8_t>(*data);
  case Scalar::U8: return *data;
  case Scalar::I16: return std::bit_cast<int16_t>(readLittleEndian<uint16_t>(data));
  case Scalar::U16: return readLittleEndian<uint16_t>(data);
  case Scalar::I32: return std::bit_cast<int32_t>(readLittleEndian<uint32_t>(data));
  case Scalar::U32: return readLittleEndian<uint32_t>(data);
  case Scalar::F32: return std::bit_cast<float>(readLittleEndian<uint32_t>(data));
  case Scalar::F64: return std::bit_cast<double>(readLittleEndian<uint64_t>(data));
  }
  return 0.0;
}

bool isSpace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

class LineTokens {
public:
  explicit LineTokens(std::string_view line) : line_(line) {}

  std::string_view pop() {
    while (!line_.empty() && isSpace(line_.front()))
      line_.remove_prefix(1);
    size_t length = 0;
    while (length < line_.size() && !isSpace(line_[length]))
      ++length;
    const auto token = line_.substr(0, length);
    line_.remove_prefix(length);
    return token;
  }

private:
  std::string_view line_;
};

template<class Number>
Number parseNumber(std::string_view token) {
  if (token.starts_with('+')) {
    token.remove_prefix(1);
    if (token.starts_with('-'))
      fail("malformed PLY number");
  }
  if (token.empty())
    fail("missing or malformed PLY number");
  Number value{};
  const auto result = std::from_chars(token.data(), token.data() + token.size(), value);
  if (result.ec != std::errc{} || result.ptr != token.data() + token.size())
    fail("malformed PLY number");
  return value;
}

std::optional<Scalar> plyScalar(std::string_view name) {
  if (name == "char" || name == "int8") return Scalar::I8;
  if (name == "uchar" || name == "uint8") return Scalar::U8;
  if (name == "short" || name == "int16") return Scalar::I16;
  if (name == "ushort" || name == "uint16") return Scalar::U16;
  if (name == "int" || name == "int32") return Scalar::I32;
  if (name == "uint" || name == "uint32") return Scalar::U32;
  if (name == "float" || name == "float32") return Scalar::F32;
  if (name == "double" || name == "float64") return Scalar::F64;
  return std::nullopt;
}

double parsePlyScalar(std::string_view token, Scalar scalar) {
  switch (scalar) {
  case Scalar::I8: return parseNumber<int8_t>(token);
  case Scalar::U8: return parseNumber<uint8_t>(token);
  case Scalar::I16: return parseNumber<int16_t>(token);
  case Scalar::U16: return parseNumber<uint16_t>(token);
  case Scalar::I32: return parseNumber<int32_t>(token);
  case Scalar::U32: return parseNumber<uint32_t>(token);
  case Scalar::F32: return parseNumber<float>(token);
  case Scalar::F64: return parseNumber<double>(token);
  }
  return 0.0;
}

struct PlyProperty {
  size_t offset;
  Scalar scalar;
  std::string name;
};

struct PlyHeader {
  bool ascii{false};
  bool relightable{false};
  size_t count{0};
  size_t stride{0};
  std::vector<PlyProperty> properties;
};

template<size_t Size>
std::string_view readLine(std::istream& input, std::array<char, Size>& line) {
  if (!input.getline(line.data(), static_cast<std::streamsize>(line.size())))
    fail("missing, truncated or oversized PLY line");
  auto size = static_cast<size_t>(input.gcount());
  if (!input.eof())
    --size; // getline counts its delimiter.
  return {line.data(), size};
}

PlyHeader readPlyHeader(std::istream& input) {
  std::array<char, 4096> line{};
  LineTokens signature(readLine(input, line));
  if (signature.pop() != "ply" || !signature.pop().empty())
    fail("missing PLY signature");
  LineTokens format(readLine(input, line));
  const auto command = format.pop();
  const auto storage = format.pop();
  if (command != "format" || (storage != "binary_little_endian" && storage != "ascii") ||
      format.pop() != "1.0" || !format.pop().empty())
    fail("expected PLY 1.0 binary_little_endian or ascii");

  PlyHeader header;
  header.ascii = storage == "ascii";
  bool seenVertex = false;
  bool vertex = false;
  bool element = false;
  for (;;) {
    if (input.tellg() > static_cast<std::streamoff>(kMaximumPlyHeaderBytes))
      fail("PLY header exceeds 64 KiB");
    LineTokens terms(readLine(input, line));
    const auto type = terms.pop();
    if (type == "end_header" && terms.pop().empty())
      break;
    if (type == "comment") {
      const auto name = terms.pop();
      if (name.starts_with("VSR_relightable_")) {
        if (name != "VSR_relightable_1" || !terms.pop().empty() || header.relightable)
          fail("invalid or unsupported relightable PLY version marker");
        header.relightable = true;
      }
      continue;
    }
    if (type.empty() || type == "obj_info")
      continue;
    if (type == "element") {
      const auto name = terms.pop();
      const auto count = parseNumber<size_t>(terms.pop());
      if (name.empty() || !terms.pop().empty())
        fail("malformed PLY element");
      element = true;
      vertex = name == "vertex";
      if (!vertex) {
        if (count != 0)
          fail("Graphdeco PLY must contain only vertex data");
        continue;
      }
      if (seenVertex || count == 0)
        fail("Graphdeco PLY requires one nonempty vertex element");
      seenVertex = true;
      header.count = count;
      continue;
    }
    if (type != "property" || !element)
      fail("unexpected PLY header field");
    if (!vertex)
      continue; // No payload from extra zero-count elements.
    const auto scalar = plyScalar(terms.pop());
    const auto name = terms.pop();
    if (!scalar || name.empty() || !terms.pop().empty() ||
        header.properties.size() >= kMaximumPlyProperties)
      fail("invalid or unsupported PLY vertex property");
    if (std::ranges::find(header.properties, name, &PlyProperty::name) != header.properties.end())
      fail("duplicate PLY vertex property");
    header.properties.push_back({header.stride, *scalar, std::string(name)});
    header.stride += scalarSize(*scalar);
  }
  if (!seenVertex || header.properties.empty())
    fail("missing Graphdeco PLY vertex data");
  return header;
}

size_t attributeIndex(const PlyHeader& header, std::string_view name) {
  const auto it = std::ranges::find(header.properties, name, &PlyProperty::name);
  if (it == header.properties.end())
    fail("missing Graphdeco PLY property " + std::string(name));
  return static_cast<size_t>(it - header.properties.begin());
}

struct PlyAttributes {
  uint32_t coefficientCount;
  std::array<size_t, 3> position;
  std::array<size_t, 3> scale;
  std::array<size_t, 4> rotation;
  size_t opacity;
  std::array<std::array<size_t, 3>, kMaximumCoefficients> coefficients{};
  struct Material {
    std::array<size_t, 3> normal;
    std::array<size_t, 3> albedo;
    size_t roughness;
    size_t metallic;
  };
  std::optional<Material> material;
};

PlyAttributes findPlyAttributes(const PlyHeader& header) {
  const auto extraCount = std::ranges::count_if(header.properties, [](const PlyProperty& property) {
    return property.name.starts_with("f_rest_");
  });
  if (extraCount != 0 && extraCount != 9 && extraCount != 24 && extraCount != 45)
    fail("Graphdeco PLY must contain complete SH degrees 0 to 3");
  PlyAttributes attributes{
      .coefficientCount = 1u + static_cast<uint32_t>(extraCount / 3),
      .position = {attributeIndex(header, "x"), attributeIndex(header, "y"), attributeIndex(header, "z")},
      .opacity = attributeIndex(header, "opacity")};
  for (size_t axis = 0; axis < 3; ++axis) {
    attributes.scale[axis] = attributeIndex(header, "scale_" + std::to_string(axis));
    attributes.coefficients[0][axis] = attributeIndex(header, "f_dc_" + std::to_string(axis));
    for (size_t coefficient = 1; coefficient < attributes.coefficientCount; ++coefficient) {
      const size_t index = axis * (attributes.coefficientCount - 1) + coefficient - 1;
      attributes.coefficients[coefficient][axis] = attributeIndex(header, "f_rest_" + std::to_string(index));
    }
  }
  for (size_t component = 0; component < attributes.rotation.size(); ++component)
    attributes.rotation[component] = attributeIndex(header, "rot_" + std::to_string(component));
  if (header.relightable) {
    attributes.material = PlyAttributes::Material{
        .normal = {attributeIndex(header, "nx"), attributeIndex(header, "ny"), attributeIndex(header, "nz")},
        .albedo = {attributeIndex(header, "albedo_0"), attributeIndex(header, "albedo_1"),
                   attributeIndex(header, "albedo_2")},
        .roughness = attributeIndex(header, "roughness"), .metallic = attributeIndex(header, "metallic")};
  }
  return attributes;
}

void appendPlySplat(GaussianSplatField& field, const PlyAttributes& attributes,
                    const std::array<double, kMaximumPlyProperties>& values,
                    const glm::dvec3& sourceOrigin) {
  GaussianSplat splat;
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    splat.position[axis] = checkedFloat(values[attributes.position[axis]] - sourceOrigin[axis]);
    const double logarithm = checkedFloat(values[attributes.scale[axis]]);
    splat.scale[axis] = checkedFloat(std::exp(logarithm));
  }
  const auto& rotation = attributes.rotation;
  splat.rotation = normalizedRotation(checkedFloat(values[rotation[1]]), checkedFloat(values[rotation[2]]),
                                      checkedFloat(values[rotation[3]]), checkedFloat(values[rotation[0]]));
  const double opacityLogit = checkedFloat(values[attributes.opacity]);
  const double expMagnitude = std::exp(-std::abs(opacityLogit));
  splat.opacity = static_cast<float>((opacityLogit >= 0.0 ? 1.0 : expMagnitude) / (1.0 + expMagnitude));
  appendSplat(field, splat);
  for (size_t coefficient = 0; coefficient < attributes.coefficientCount; ++coefficient) {
    const auto& channels = attributes.coefficients[coefficient];
    field.coefficients.emplace_back(checkedFloat(values[channels[0]]), checkedFloat(values[channels[1]]),
                                    checkedFloat(values[channels[2]]));
  }
  if (attributes.material) {
    const auto& indices = *attributes.material;
    const auto unitScalar = [&](size_t index) {
      if (!(values[index] >= 0.0 && values[index] <= 1.0))
        fail("relightable PLY albedo, roughness and metallic must be in [0, 1]");
      return static_cast<float>(values[index]);
    };
    const glm::dvec3 normal{checkedFloat(values[indices.normal[0]]), checkedFloat(values[indices.normal[1]]),
                            checkedFloat(values[indices.normal[2]])};
    const double length = glm::length(normal);
    if (length <= 0.0)
      fail("relightable PLY normal must have nonzero length");
    field.materials.push_back({.normal = glm::vec3(normal / length), .roughness = unitScalar(indices.roughness),
        .albedo = {unitScalar(indices.albedo[0]), unitScalar(indices.albedo[1]), unitScalar(indices.albedo[2])},
        .metallic = unitScalar(indices.metallic)});
  }
}

enum class AttributeKind { Position, Rotation, Scale, Opacity, Coefficient, Index };

std::optional<Scalar> gltfScalar(int componentType) {
  switch (componentType) {
  case TINYGLTF_COMPONENT_TYPE_BYTE: return Scalar::I8;
  case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE: return Scalar::U8;
  case TINYGLTF_COMPONENT_TYPE_SHORT: return Scalar::I16;
  case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT: return Scalar::U16;
  case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT: return Scalar::U32;
  case TINYGLTF_COMPONENT_TYPE_FLOAT: return Scalar::F32;
  default: return std::nullopt;
  }
}

bool supportedType(AttributeKind kind, Scalar scalar, bool normalized, bool quantizedPosition) {
  const bool signedInteger = scalar == Scalar::I8 || scalar == Scalar::I16;
  const bool unsignedInteger = scalar == Scalar::U8 || scalar == Scalar::U16;
  if (kind == AttributeKind::Index)
    return !normalized && (unsignedInteger || scalar == Scalar::U32);
  if (scalar == Scalar::F32)
    return !normalized;
  switch (kind) {
  case AttributeKind::Position: return quantizedPosition && (signedInteger || unsignedInteger);
  case AttributeKind::Rotation: return normalized && signedInteger;
  case AttributeKind::Scale: return unsignedInteger;
  case AttributeKind::Opacity: return normalized && unsignedInteger;
  default: return false;
  }
}

struct ByteRows {
  const unsigned char* data{nullptr};
  size_t stride{0};

  const unsigned char* row(size_t index) const {
    return data ? data + index * stride : nullptr;
  }
};

template<class T>
const T& indexed(const std::vector<T>& values, int index, std::string_view description) {
  if (index < 0 || static_cast<size_t>(index) >= values.size())
    fail("invalid glTF " + std::string(description) + " index");
  return values[static_cast<size_t>(index)];
}

ByteRows gltfRows(const tinygltf::Model& model, int viewIndex, size_t offset,
                  size_t count, size_t componentWidth, size_t rowWidth, bool packed) {
  const auto& view = indexed(model.bufferViews, viewIndex, "buffer view");
  const auto& buffer = indexed(model.buffers, view.buffer, "buffer");
  if (view.extensions.contains("EXT_meshopt_compression") ||
      view.extensions.contains("KHR_meshopt_compression"))
    fail("compressed Gaussian splat buffers are unsupported");
  const size_t stride = view.byteStride != 0 ? view.byteStride : rowWidth;
  if (view.byteOffset > buffer.data.size() || view.byteLength > buffer.data.size() - view.byteOffset ||
      offset > view.byteLength || (packed && view.byteStride != 0) ||
      stride < rowWidth || stride % componentWidth != 0 ||
      offset % componentWidth != 0 || (view.byteOffset + offset) % componentWidth != 0)
    fail("invalid glTF accessor byte range or stride");
  const size_t available = view.byteLength - offset;
  if (count == 0 || available < rowWidth || count - 1 > (available - rowWidth) / stride)
    fail("glTF accessor extends past its buffer view");
  return {buffer.data.data() + view.byteOffset + offset, stride};
}

struct GltfAccessor {
  size_t count{0};
  Scalar scalar{Scalar::F32};
  bool normalized{false};
  ByteRows base{};
  size_t sparseCount{0};
  Scalar sparseIndexType{Scalar::U8};
  ByteRows sparseIndices{};
  ByteRows sparseValues{};

  size_t sparseIndex(size_t i) const {
    return static_cast<size_t>(readScalar(sparseIndices.row(i), sparseIndexType));
  }

  const unsigned char* row(size_t i) const {
    // The sparse indices are strictly increasing; lookups must also work
    // for indexed POINTS whose vertex indices do not arrive in order.
    size_t begin = 0;
    size_t end = sparseCount;
    while (begin < end) {
      const size_t middle = begin + (end - begin) / 2;
      if (sparseIndex(middle) < i)
        begin = middle + 1;
      else
        end = middle;
    }
    if (begin < sparseCount && sparseIndex(begin) == i)
      return sparseValues.row(begin);
    return base.row(i);
  }

  float component(const unsigned char* element, size_t i) const {
    if (!element)
      return 0.0f; // Accessors may start at zero before sparse overrides.
    double value = readScalar(element + i * scalarSize(scalar), scalar);
    if (normalized) {
      switch (scalar) {
      case Scalar::I8: value = std::max(-1.0, value / 127.0); break;
      case Scalar::I16: value = std::max(-1.0, value / 32767.0); break;
      case Scalar::U8: value /= 255.0; break;
      case Scalar::U16: value /= 65535.0; break;
      default: break;
      }
    }
    return checkedFloat(value);
  }

  glm::vec3 vec3(size_t i) const {
    const auto* element = row(i);
    return {component(element, 0), component(element, 1), component(element, 2)};
  }
};

GltfAccessor gltfAccessor(const tinygltf::Model& model, int index, AttributeKind kind,
                          int shape, size_t channels, bool quantizedPosition,
                          std::stop_token stop) {
  const auto& accessor = indexed(model.accessors, index, "accessor");
  const auto scalar = gltfScalar(accessor.componentType);
  if (!scalar || accessor.type != shape || accessor.count == 0 ||
      !supportedType(kind, *scalar, accessor.normalized, quantizedPosition))
    fail("invalid glTF splat attribute type, count or normalization");
  const size_t componentWidth = scalarSize(*scalar);
  const size_t rowWidth = channels * componentWidth;
  GltfAccessor result{.count = accessor.count, .scalar = *scalar, .normalized = accessor.normalized};
  if (accessor.bufferView != -1)
    result.base = gltfRows(model, accessor.bufferView, accessor.byteOffset, accessor.count,
                          componentWidth, rowWidth, kind == AttributeKind::Index);
  else if (accessor.byteOffset != 0)
    fail("glTF accessor without a buffer view cannot have an offset");
  if (!accessor.sparse.isSparse)
    return result;

  const auto& sparse = accessor.sparse;
  const auto indexType = gltfScalar(sparse.indices.componentType);
  if (!indexType || !supportedType(AttributeKind::Index, *indexType, false, false) ||
      sparse.count <= 0 || static_cast<size_t>(sparse.count) > accessor.count)
    fail("invalid sparse glTF accessor");
  result.sparseCount = static_cast<size_t>(sparse.count);
  result.sparseIndexType = *indexType;
  const size_t indexWidth = scalarSize(*indexType);
  result.sparseIndices = gltfRows(model, sparse.indices.bufferView, sparse.indices.byteOffset,
                                  result.sparseCount, indexWidth, indexWidth, true);
  result.sparseValues = gltfRows(model, sparse.values.bufferView, sparse.values.byteOffset,
                                result.sparseCount, componentWidth, rowWidth, true);
  size_t previous = 0;
  for (size_t i = 0; i < result.sparseCount; ++i) {
    if ((i & 4095u) == 0)
      checkStopped(stop);
    const size_t current = result.sparseIndex(i);
    if (current >= result.count || (i != 0 && current <= previous))
      fail("sparse glTF indices must be increasing and in range");
    previous = current;
  }
  return result;
}

int attributeIndex(const tinygltf::Primitive& primitive, std::string_view name) {
  const auto found = primitive.attributes.find(std::string(name));
  if (found == primitive.attributes.end())
    fail("missing glTF splat attribute " + std::string(name));
  return found->second;
}

std::vector<GltfAccessor> readHarmonicAccessors(const tinygltf::Model& model,
                                              const tinygltf::Primitive& primitive,
                                              std::stop_token stop) {
  std::vector<GltfAccessor> harmonics;
  harmonics.reserve(kMaximumCoefficients);
  for (uint32_t degree = 0; degree <= 3; ++degree) {
    bool present = false;
    bool missing = false;
    for (uint32_t order = 0; order < degree * 2 + 1; ++order) {
      const std::string semantic = std::string(kHarmonicAttribute) + std::to_string(degree) +
          "_COEF_" + std::to_string(order);
      const auto attribute = primitive.attributes.find(semantic);
      if (attribute == primitive.attributes.end()) {
        missing = true;
        continue;
      }
      present = true;
      harmonics.push_back(gltfAccessor(model, attribute->second, AttributeKind::Coefficient,
                                       TINYGLTF_TYPE_VEC3, 3, false, stop));
    }
    if ((degree == 0 && !present) || (present && (missing || harmonics.size() != (degree + 1) * (degree + 1))))
      fail("glTF splats require complete, consecutive SH degrees starting at degree 0");
  }
  const auto specified = std::ranges::count_if(primitive.attributes, [](const auto& attribute) {
    return attribute.first.starts_with(kHarmonicAttribute);
  });
  if (static_cast<size_t>(specified) != harmonics.size())
    fail("unexpected or unsupported glTF splat SH coefficient");
  return harmonics;
}

std::string_view extensionString(const tinygltf::Value& extension, const char* name,
                                 std::string_view fallback = {}) {
  if (!extension.Has(name)) {
    if (fallback.empty())
      fail("missing glTF splat extension field " + std::string(name));
    return fallback;
  }
  const auto& value = extension.Get(name);
  if (!value.IsString())
    fail("expected string for glTF splat extension field " + std::string(name));
  return value.Get<std::string>();
}

GaussianSplatColorSpace gltfColorSpace(const tinygltf::Primitive& primitive,
                                      const tinygltf::Value& extension) {
  if (!extension.IsObject() || primitive.mode != TINYGLTF_MODE_POINTS)
    fail("glTF Gaussian splat primitive must be POINTS with an extension object");
  if (extensionString(extension, "kernel") != "ellipse" ||
      extensionString(extension, "projection", "perspective") != "perspective" ||
      extensionString(extension, "sortingMethod", "cameraDistance") != "cameraDistance")
    fail("unsupported glTF Gaussian splat kernel, projection or sorting mode");
  if (extension.Has("extensions")) {
    const auto& nested = extension.Get("extensions");
    if (!nested.IsObject() || !nested.Get<tinygltf::Value::Object>().empty())
      fail("extended or compressed glTF Gaussian splats are unsupported");
  }
  if (primitive.extensions.contains("KHR_draco_mesh_compression"))
    fail("compressed Gaussian splat primitives are unsupported");
  const auto color = extensionString(extension, "colorSpace");
  if (color == "lin_rec709_display")
    return GaussianSplatColorSpace::Linear;
  if (color == "srgb_rec709_display")
    return GaussianSplatColorSpace::Srgb;
  fail("unsupported glTF Gaussian splat color space");
}

GaussianSplatField readGltfField(const tinygltf::Model& model, const tinygltf::Primitive& primitive,
                                const tinygltf::Value& extension, size_t meshIndex, size_t primitiveIndex,
                                bool quantizedPosition, size_t& remainingBytes, size_t& remainingGpuBytes,
                                std::stop_token stop) {
  const auto colorSpace = gltfColorSpace(primitive, extension);
  if (!primitive.targets.empty())
    fail("morph animating individual glTF Gaussian splats is unsupported");
  const auto readAttribute = [&](std::string_view name, AttributeKind kind, int shape, size_t channels) {
    return gltfAccessor(model, attributeIndex(primitive, name), kind, shape, channels, quantizedPosition, stop);
  };
  const auto position = readAttribute("POSITION", AttributeKind::Position, TINYGLTF_TYPE_VEC3, 3);
  const auto scale = readAttribute("KHR_gaussian_splatting:SCALE", AttributeKind::Scale, TINYGLTF_TYPE_VEC3, 3);
  const auto rotation = readAttribute("KHR_gaussian_splatting:ROTATION", AttributeKind::Rotation, TINYGLTF_TYPE_VEC4, 4);
  const auto opacity = readAttribute("KHR_gaussian_splatting:OPACITY", AttributeKind::Opacity, TINYGLTF_TYPE_SCALAR, 1);
  const auto harmonics = readHarmonicAccessors(model, primitive, stop);
  auto matchingCount = [&position](const GltfAccessor& attribute) {
    return attribute.count == position.count;
  };
  if (!matchingCount(scale) || !matchingCount(rotation) || !matchingCount(opacity) ||
      !std::ranges::all_of(harmonics, matchingCount))
    fail("glTF Gaussian splat attributes have different vertex counts");

  std::optional<GltfAccessor> indices;
  if (primitive.indices != -1)
    indices = gltfAccessor(model, primitive.indices, AttributeKind::Index, TINYGLTF_TYPE_SCALAR, 1, false, stop);
  const size_t count = indices ? indices->count : position.count;
  GaussianSplatField field{
      .sourceMesh = meshIndex, .sourcePrimitive = primitiveIndex, .colorSpace = colorSpace,
      .coefficientCount = static_cast<uint32_t>(harmonics.size())};
  reserveField(field, count, remainingBytes, remainingGpuBytes);
  // SNORM8 can move each component by up to one quantization step.
  const double rotationTolerance = rotation.scalar == Scalar::I8 ? 0.016 : 0.001;
  for (size_t i = 0; i < count; ++i) {
    if ((i & 4095u) == 0)
      checkStopped(stop);
    size_t vertex = i;
    if (indices) {
      const auto* element = indices->row(i);
      vertex = element ? static_cast<size_t>(readScalar(element, indices->scalar)) : 0;
      if (vertex >= position.count)
        fail("glTF Gaussian splat index is out of range");
    }
    const auto* xyzw = rotation.row(vertex);
    const auto quaternion = normalizedRotation(rotation.component(xyzw, 0), rotation.component(xyzw, 1),
                                                rotation.component(xyzw, 2), rotation.component(xyzw, 3),
                                                rotationTolerance);
    appendSplat(field, {.position = position.vec3(vertex), .scale = scale.vec3(vertex),
                        .rotation = quaternion, .opacity = opacity.component(opacity.row(vertex), 0)});
    for (const auto& coefficient : harmonics)
      field.coefficients.push_back(coefficient.vec3(vertex));
  }
  return field;
}

} // namespace

size_t GaussianSplatAsset::splatCount() const {
  size_t count = 0;
  for (const auto& field : fields)
    count += field.splats.size();
  return count;
}

uint32_t GaussianSplatAsset::sphericalHarmonicCoefficientCount() const {
  uint32_t count = 0;
  for (const auto& field : fields)
    count = std::max(count, field.coefficientCount);
  return count;
}

bool GaussianSplatAsset::hasRelightableMaterials() const {
  return std::ranges::any_of(fields, [](const auto& field) { return !field.materials.empty(); });
}

GaussianSplatAsset loadGaussianSplatPly(const std::filesystem::path& path,
                                       uintmax_t maxInputBytes, std::stop_token stop,
                                       const glm::dvec3& sourceOrigin, size_t maxGpuBytes) {
  checkStopped(stop);
  const uintmax_t inputBytes = std::filesystem::file_size(path);
  if (inputBytes > maxInputBytes || inputBytes > static_cast<uintmax_t>(std::numeric_limits<std::streamoff>::max()))
    fail("PLY file exceeds the input byte budget");
  std::ifstream input(path, std::ios::binary);
  if (!input)
    fail("cannot open PLY file");
  const auto header = readPlyHeader(input);
  const auto attributes = findPlyAttributes(header);
  const std::streamoff payloadStart = input.tellg();
  if (payloadStart < 0 || static_cast<uintmax_t>(payloadStart) > inputBytes)
    fail("malformed PLY payload offset");
  const auto payloadBytes = inputBytes - static_cast<uintmax_t>(payloadStart);
  const auto minimumRowBytes = header.ascii ? 2 * header.properties.size() - 1 : header.stride;
  if (header.count > payloadBytes / minimumRowBytes ||
      (!header.ascii && static_cast<uintmax_t>(header.count) * header.stride != payloadBytes))
    fail("PLY vertex count does not match the payload size");

  GaussianSplatAsset asset;
  auto& field = asset.fields.emplace_back();
  field.coefficientCount = attributes.coefficientCount;
  size_t remainingBytes = kMaximumDecodedBytes;
  reserveField(field, header.count, remainingBytes, maxGpuBytes, header.relightable);
  std::array<char, 16384> asciiRow{};
  std::array<unsigned char, kMaximumPlyProperties * sizeof(double)> binaryRow{};
  std::array<double, kMaximumPlyProperties> values{};
  for (size_t vertex = 0; vertex < header.count; ++vertex) {
    if ((vertex & 4095u) == 0)
      checkStopped(stop);
    if (header.ascii) {
      LineTokens row(readLine(input, asciiRow));
      for (size_t i = 0; i < header.properties.size(); ++i)
        values[i] = parsePlyScalar(row.pop(), header.properties[i].scalar);
      if (!row.pop().empty())
        fail("extra values in PLY vertex row");
    } else {
      if (!input.read(reinterpret_cast<char*>(binaryRow.data()), static_cast<std::streamsize>(header.stride)))
        fail("truncated PLY vertex row");
      for (size_t i = 0; i < header.properties.size(); ++i) {
        const auto& property = header.properties[i];
        values[i] = readScalar(binaryRow.data() + property.offset, property.scalar);
      }
    }
    appendPlySplat(field, attributes, values, sourceOrigin);
  }
  if (header.ascii && (input >> std::ws).peek() != std::char_traits<char>::eof())
    fail("extra data after PLY vertices");
  checkStopped(stop);
  return asset;
}

GaussianSplatAsset loadGaussianSplatGltf(const tinygltf::Model& model, std::stop_token stop, size_t maxGpuBytes) {
  checkStopped(stop);
  const std::string extensionKey(kGaussianSplatGltfExtension);
  const auto quantizedPosition = std::ranges::find(model.extensionsUsed, "KHR_mesh_quantization") !=
      model.extensionsUsed.end();
  GaussianSplatAsset asset;
  size_t remainingBytes = kMaximumDecodedBytes;
  for (size_t meshIndex = 0; meshIndex < model.meshes.size(); ++meshIndex) {
    checkStopped(stop);
    const auto& mesh = model.meshes[meshIndex];
    for (size_t primitiveIndex = 0; primitiveIndex < mesh.primitives.size(); ++primitiveIndex) {
      const auto& primitive = mesh.primitives[primitiveIndex];
      const auto extension = primitive.extensions.find(extensionKey);
      if (extension == primitive.extensions.end())
        continue;
      asset.fields.push_back(readGltfField(model, primitive, extension->second, meshIndex, primitiveIndex,
                                          quantizedPosition, remainingBytes, maxGpuBytes, stop));
    }
  }
  for (const auto& node : model.nodes) {
    if (node.mesh < 0 || (node.skin < 0 && !node.extensions.contains("EXT_mesh_gpu_instancing")))
      continue;
    if (std::ranges::binary_search(asset.fields, static_cast<size_t>(node.mesh), {},
                                   &GaussianSplatField::sourceMesh))
      fail("skin and GPU-instancing extensions are not supported on splat nodes");
  }
  checkStopped(stop);
  return asset;
}

} // namespace container::scene
