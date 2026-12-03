#include "Container/renderer/core/BopModelGeometry.h"

#include "Container/robotics/RoboticsScene.h"
#include "Container/utility/AtomicFile.h"

#include <glm/glm.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace container::renderer {
namespace {

using Json = nlohmann::json;
constexpr double millimetersPerMeter = 1000.;
constexpr size_t maxBopModels = 999999;
using Topology = std::vector<std::tuple<uint32_t, uint32_t, bool>>;

bool finite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool affine(const glm::dmat4& transform) {
  for (int column = 0; column < 4; ++column) {
    if (!finite(glm::dvec3(transform[column])) ||
        std::abs(transform[column][3] - double(column == 3)) > 1e-10 ||
        !std::isfinite(transform[column][3]))
      return false;
  }
  return true;
}

double checkedDeterminant(const glm::dmat3& linear) {
  const double determinant = glm::determinant(linear);
  const double axisProduct = glm::length(linear[0]) * glm::length(linear[1]) * glm::length(linear[2]);
  if (!std::isfinite(determinant) || !std::isfinite(axisProduct) || !(axisProduct > 0) ||
      std::abs(determinant) <= axisProduct * 1e-12)
    throw std::invalid_argument("BOP geometry requires a nonsingular affine placement");
  return determinant;
}

glm::dmat3 modelBasis(const glm::dmat3& primitiveToWorld) {
  const glm::dvec3 x = glm::normalize(primitiveToWorld[0]);
  const glm::dvec3 authoredY = -primitiveToWorld[2];
  const glm::dvec3 y = glm::normalize(authoredY - glm::dot(authoredY, x) * x);
  return {x, y, glm::cross(x, y)};
}

struct Bounds {
  glm::dvec3 minimum;
  glm::dvec3 maximum;

  glm::dvec3 size() const { return maximum - minimum; }
};

Bounds bounds(std::span<const glm::dvec3> points) {
  Bounds result{points.front(), points.front()};
  for (const auto& point : points) {
    result.minimum = glm::min(result.minimum, point);
    result.maximum = glm::max(result.maximum, point);
  }
  return result;
}

double squaredDistance(glm::dvec3 delta) {
  return glm::dot(delta, delta);
}

// Exact farthest-point search. Hierarchical bounds prune pairs whose possible
// separation cannot improve the current measured diameter.
class DiameterSearch {
 public:
  explicit DiameterSearch(std::span<const glm::dvec3> points) : points_(points.begin(), points.end()) {}

  double measure() {
    const auto root = build(0, points_.size());
    search(root, root);
    return std::sqrt(bestSquared_);
  }

 private:
  struct Node {
    Bounds box;
    size_t first, pastLast;
    size_t left{}, right{};

    size_t count() const { return pastLast - first; }
    bool leaf() const { return left == right; }
  };

  size_t build(size_t first, size_t pastLast) {
    const auto box = bounds(std::span<const glm::dvec3>(points_).subspan(first, pastLast - first));
    const auto node = nodes_.size();
    nodes_.push_back({box, first, pastLast});
    if (pastLast - first <= 24) return node;

    const auto diagonal = box.size();
    int axis = diagonal.y > diagonal.x ? 1 : 0;
    if (diagonal.z > diagonal[axis]) axis = 2;
    // Every point in this leaf is identical. Checking one is enough.
    if (diagonal[axis] == 0) {
      nodes_[node].pastLast = first + 1;
      return node;
    }

    const auto middle = first + (pastLast - first) / 2;
    std::nth_element(points_.begin() + first, points_.begin() + middle, points_.begin() + pastLast,
        [axis](const auto& a, const auto& b) { return a[axis] < b[axis]; });
    const auto left = build(first, middle);
    const auto right = build(middle, pastLast);
    nodes_[node].left = left;
    nodes_[node].right = right;
    return node;
  }

  double maximumSquared(size_t first, size_t second) const {
    const auto a = nodes_[first].box, b = nodes_[second].box;
    return squaredDistance(glm::max(glm::abs(a.maximum - b.minimum), glm::abs(b.maximum - a.minimum)));
  }

  void search(size_t first, size_t second) {
    if (maximumSquared(first, second) <= bestSquared_) return;
    const auto& a = nodes_[first];
    const auto& b = nodes_[second];
    if (a.leaf() && b.leaf()) {
      for (size_t i = a.first; i < a.pastLast; ++i)
        for (size_t j = first == second ? i + 1 : b.first; j < b.pastLast; ++j)
          bestSquared_ = std::max(bestSquared_, squaredDistance(points_[i] - points_[j]));
      return;
    }

    if (first == second) {
      search(a.left, a.right);
      search(a.left, a.left);
      search(a.right, a.right);
      return;
    }
    if (!b.leaf() && (a.leaf() || a.count() < b.count())) {
      search(second, first);
      return;
    }
    auto left = a.left, right = a.right;
    if (maximumSquared(left, second) < maximumSquared(right, second)) std::swap(left, right);
    search(left, second);
    search(right, second);
  }

  std::vector<glm::dvec3> points_;
  std::vector<Node> nodes_;
  double bestSquared_{};
};

void appendTriangles(BopGeometryModel& model, const BopGeometryDraw& draw, const glm::dmat4& worldFromRenderer,
                     const glm::dmat3& basis, glm::dvec3 origin, std::span<const geometry::Vertex> source,
                     std::span<const uint32_t> indices) {
  const auto transform = worldFromRenderer * draw.rendererFromPrimitive;
  const auto linear = glm::dmat3(transform);
  const bool reflected = checkedDeterminant(linear) < 0;
  const auto fromWorld = glm::transpose(basis);
  const auto positionTransform = fromWorld * linear;
  const auto normalTransform = fromWorld * glm::transpose(glm::inverse(linear));
  const auto translation = fromWorld * (glm::dvec3(transform[3]) - origin);
  std::unordered_map<uint32_t, uint32_t> vertexIds;
  for (size_t triangle = 0; triangle < indices.size(); triangle += 3) {
    std::array<uint32_t, 3> face{};
    for (size_t corner = 0; corner < 3; ++corner) {
      const auto vertexIndex = indices[triangle + corner];
      if (vertexIndex >= source.size() || model.positionsMeters.size() >= std::numeric_limits<uint32_t>::max())
        throw std::invalid_argument("BOP triangle references an invalid mesh vertex");
      const auto [vertex, inserted] = vertexIds.try_emplace(vertexIndex, static_cast<uint32_t>(model.positionsMeters.size()));
      face[corner] = vertex->second;
      if (!inserted) continue;

      const auto& row = source[vertexIndex];
      const auto position = positionTransform * glm::dvec3(row.position) + translation;
      const auto normal = normalTransform * glm::dvec3(row.normal);
      const double length = glm::length(normal);
      if (!finite(position) || !finite(normal) || !std::isfinite(length))
        throw std::invalid_argument("BOP source geometry contains a nonfinite position or normal");
      model.positionsMeters.push_back(position);
      model.normals.push_back(length > 0 ? normal / length : glm::dvec3(0));
    }
    if (reflected) std::swap(face[1], face[2]);
    model.indices.insert(model.indices.end(), face.begin(), face.end());
    model.doubleSided.push_back(draw.doubleSided);
  }
}

bool nearlyEqual(glm::dvec3 first, glm::dvec3 second, double tolerance) {
  return glm::all(glm::lessThanEqual(glm::abs(first - second), glm::dvec3(tolerance)));
}

bool sameModel(const BopGeometryModel& first, const BopGeometryModel& second, double positionTolerance) {
  if (first.indices != second.indices || first.doubleSided != second.doubleSided ||
      first.positionsMeters.size() != second.positionsMeters.size())
    return false;
  constexpr double normalTolerance = 8. * std::numeric_limits<float>::epsilon();
  for (size_t i = 0; i < first.positionsMeters.size(); ++i)
    if (!nearlyEqual(first.positionsMeters[i], second.positionsMeters[i], positionTolerance) ||
        !nearlyEqual(first.normals[i], second.normals[i], normalTolerance))
      return false;
  return true;
}

Json matrixColumns(const glm::dmat4& transform) {
  Json columns = Json::array();
  for (auto column = 0; column < 4; ++column) {
    const auto& value = transform[column];
    columns.push_back({value.x, value.y, value.z, value.w});
  }
  return columns;
}

void writePly(const std::filesystem::path& path, const BopGeometryModel& model) {
  util::streamFileAtomically(path, [&](const auto& append) {
    std::string buffer = std::format(
        "ply\nformat ascii 1.0\ncomment BOP model positions in millimetres\n"
        "element vertex {}\nproperty double x\nproperty double y\nproperty double z\n"
        "property double nx\nproperty double ny\nproperty double nz\n"
        "element face {}\nproperty list uchar uint vertex_indices\nend_header\n",
        model.positionsMeters.size(), model.indices.size() / 3);
    constexpr size_t chunkBytes = 64 * 1024;
    buffer.reserve(chunkBytes);
    const auto flushChunk = [&] {
      if (buffer.size() < chunkBytes) return;
      append(buffer);
      buffer.clear();
    };
    for (size_t i = 0; i < model.positionsMeters.size(); ++i) {
      const auto point = model.positionsMeters[i] * millimetersPerMeter;
      const auto normal = model.normals[i];
      std::format_to(std::back_inserter(buffer), "{:.17g} {:.17g} {:.17g} {:.17g} {:.17g} {:.17g}\n",
          point.x, point.y, point.z, normal.x, normal.y, normal.z);
      flushChunk();
    }
    for (size_t i = 0; i < model.indices.size(); i += 3) {
      std::format_to(std::back_inserter(buffer), "3 {} {} {}\n",
          model.indices[i], model.indices[i + 1], model.indices[i + 2]);
      flushChunk();
    }
    if (!buffer.empty()) append(buffer);
  }, util::AtomicFilePublication::CreateNew);
}

} // namespace

BopGeometry buildBopGeometry(std::span<const geometry::Vertex> vertices, std::span<const uint32_t> sourceIndices,
                             std::span<const BopGeometryDraw> draws) {
  if (draws.empty())
    throw std::invalid_argument("BOP geometry requires at least one annotated triangle draw");

  std::map<uint32_t, std::vector<const BopGeometryDraw*>> occurrences;
  for (const auto& draw : draws) {
    if (!draw.instanceId || !draw.indexCount || draw.indexCount % 3 ||
        size_t(draw.firstIndex) + draw.indexCount > sourceIndices.size() || !affine(draw.rendererFromPrimitive))
      throw std::invalid_argument("BOP geometry requires valid labelled triangle ranges and affine transforms");
    occurrences[draw.instanceId].push_back(&draw);
  }

  const auto worldFromRenderer = robotics::rendererToRosTransform(1.);
  BopGeometry result;
  result.instances.reserve(occurrences.size());
  std::map<Topology, std::vector<uint32_t>> topologyModels;
  const auto rangeKey = [](const BopGeometryDraw* draw) {
    return std::tuple(draw->firstIndex, draw->indexCount, draw->doubleSided);
  };
  for (auto& [instanceId, parts] : occurrences) {
    std::ranges::stable_sort(parts, {}, rangeKey);
    const auto anchor = worldFromRenderer * parts.front()->rendererFromPrimitive;
    (void)checkedDeterminant(glm::dmat3(anchor));
    const auto rotation = modelBasis(glm::dmat3(anchor));
    const auto origin = glm::dvec3(anchor[3]);

    BopGeometryModel model;
    Topology topology;
    for (const auto* draw : parts) {
      topology.push_back(rangeKey(draw));
      appendTriangles(model, *draw, worldFromRenderer, rotation, origin, vertices,
          sourceIndices.subspan(draw->firstIndex, draw->indexCount));
    }
    const auto modelBounds = bounds(model.positionsMeters);
    const auto center = modelBounds.minimum + modelBounds.size() * .5;
    for (auto& point : model.positionsMeters) point -= center;
    const double extent = glm::length(modelBounds.size());
    if (!(extent > 0) || !std::isfinite(extent))
      throw std::invalid_argument("BOP geometry requires a finite nonzero model extent");

    // Equal geometry imported through different rigid rotations can differ in
    // the final float world matrix by roundoff. Compare baked geometry from
    // the same source ranges within that precision before sharing a model ID.
    const double positionTolerance = 8. * std::numeric_limits<float>::epsilon() * extent;
    auto& candidates = topologyModels[topology];
    const auto found = std::ranges::find_if(candidates, [&](uint32_t id) {
      return sameModel(result.models[id - 1], model, positionTolerance);
    });
    uint32_t modelId;
    if (found != candidates.end()) {
      modelId = *found;
    } else {
      if (result.models.size() >= maxBopModels)
        throw std::invalid_argument("BOP geometry exceeds the six-digit model ID limit");
      modelId = static_cast<uint32_t>(result.models.size() + 1);
      model.modelId = modelId;
      candidates.push_back(modelId);
      result.models.push_back(std::move(model));
    }
    glm::dmat4 worldFromModel(rotation);
    worldFromModel[3] = glm::dvec4(origin + rotation * center, 1.);
    result.instances.push_back({instanceId, modelId, worldFromModel});
  }
  return result;
}

void writeBopGeometry(const BopGeometry& geometry, const std::filesystem::path& captureDirectory) {
  if (geometry.models.empty() || geometry.instances.empty())
    throw std::invalid_argument("BOP geometry has no models or instances");
  std::filesystem::create_directories(captureDirectory / "bop/models");
  Json models = Json::array();
  for (const auto& model : geometry.models) {
    if (model.positionsMeters.empty() || model.positionsMeters.size() != model.normals.size() ||
        model.indices.empty() || model.indices.size() % 3)
      throw std::invalid_argument("BOP geometry requires complete position, normal, and triangle buffers");
    const auto path = std::format("bop/models/obj_{:06}.ply", model.modelId);
    const auto modelBounds = bounds(model.positionsMeters);
    const auto minimum = modelBounds.minimum * millimetersPerMeter;
    const auto size = modelBounds.size() * millimetersPerMeter;
    const auto diameter = DiameterSearch(model.positionsMeters).measure() * millimetersPerMeter;
    models.push_back({{"modelId", model.modelId}, {"mesh", path},
        {"modelsInfo", {{"min_x", minimum.x}, {"min_y", minimum.y}, {"min_z", minimum.z},
                        {"size_x", size.x}, {"size_y", size.y}, {"size_z", size.z}, {"diameter", diameter}}}});
    writePly(captureDirectory / path, model);
  }
  Json instances = Json::array();
  for (const auto& instance : geometry.instances)
    instances.push_back({{"instanceId", instance.instanceId}, {"modelId", instance.modelId},
                         {"worldFromModel", matrixColumns(instance.worldFromModel)}});
  const Json manifest{{"schema", "container.bop-geometry"}, {"version", 1},
      {"models", std::move(models)}, {"instances", std::move(instances)},
      {"frameMaskPattern", "bop/frame-%08d.json"}};
  util::writeFileAtomically(captureDirectory / "bop-geometry.json", manifest.dump(2) + "\n",
                            util::AtomicFilePublication::CreateNew);
}

} // namespace container::renderer
