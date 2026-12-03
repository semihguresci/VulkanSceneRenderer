#include "Container/renderer/core/BopModelGeometry.h"
#include "Container/robotics/RoboticsScene.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace container;
using namespace container::renderer;

const std::array<geometry::Vertex, 4> shape{
    geometry::Vertex{.position = {0, 0, 0}, .normal = {0, 0, 1}},
    geometry::Vertex{.position = {2, 0, 0}, .normal = {0, 0, 1}},
    geometry::Vertex{.position = {0, 1, 0}, .normal = {0, 0, 1}},
    geometry::Vertex{.position = {1, 1, 0}, .normal = {0, 0, 1}}};
constexpr std::array<uint32_t, 6> faces{0, 1, 2, 1, 3, 2};

void near(glm::dvec3 first, glm::dvec3 second, double tolerance = 1e-10) {
  for (int axis = 0; axis < 3; ++axis) EXPECT_NEAR(first[axis], second[axis], tolerance);
}

void checkRigid(const glm::dmat4& worldFromModel) {
  const glm::dmat3 rotation(worldFromModel);
  EXPECT_NEAR(glm::determinant(rotation), 1., 1e-12);
  const auto identity = glm::transpose(rotation) * rotation;
  for (int axis = 0; axis < 3; ++axis) near(identity[axis], glm::dmat3(1)[axis]);
}

TEST(BopModelGeometry, RepeatedDrawsShareAnUprightCenteredModel) {
  const glm::dmat4 first(1.);
  const glm::mat4 placed = glm::translate(glm::mat4(1.f), glm::vec3(3.f, 2.f, -4.f)) *
      glm::rotate(glm::mat4(1.f), .71f, glm::normalize(glm::vec3(1.f, 2.f, 3.f)));
  const glm::dmat4 second(placed);
  const std::array<BopGeometryDraw, 4> draws{{
      {0xf0000007u, 3, 3, second, true}, {9, 0, 3, first, false},
      {0xf0000007u, 0, 3, second, false}, {9, 3, 3, first, true}}};
  const auto result = buildBopGeometry(shape, faces, draws);
  ASSERT_EQ(result.models.size(), 1u);
  ASSERT_EQ(result.instances.size(), 2u);
  EXPECT_EQ(result.instances[0].instanceId, 9u);
  EXPECT_EQ(result.instances[1].instanceId, 0xf0000007u);
  EXPECT_EQ(result.instances[0].modelId, result.instances[1].modelId);
  const auto& model = result.models[0];
  ASSERT_EQ(model.positionsMeters.size(), 6u);
  EXPECT_EQ(model.doubleSided, (std::vector<bool>{false, true}));
  near(model.positionsMeters[0], {-1., 0., -.5});
  near(model.positionsMeters[1], {1., 0., -.5});
  near(model.positionsMeters[2], {-1., 0., .5});
  near(model.normals[0], {0., -1., 0.});
  const auto rosFromRenderer = robotics::rendererToRosTransform(1.);
  for (size_t instance = 0; instance < result.instances.size(); ++instance) {
    const auto& pose = result.instances[instance].worldFromModel;
    checkRigid(pose);
    for (size_t i = 0; i < faces.size(); ++i) {
      const auto actual = pose * glm::dvec4(model.positionsMeters[model.indices[i]], 1.);
      const auto target = rosFromRenderer * (instance == 0 ? first : second) *
                          glm::dvec4(shape[faces[i]].position, 1.);
      near(glm::dvec3(actual), glm::dvec3(target), 4e-7);
    }
  }
}

TEST(BopModelGeometry, BakesAnisotropicScaleShearAndReflectionIntoDistinctGeometry) {
  glm::dmat4 baseline(1.);
  glm::dmat4 scaled{glm::dvec4(2., .1, 0., 0.), glm::dvec4(.25, .6, 0., 0.),
                    glm::dvec4(0., .17, .9, 0.), glm::dvec4(-2., 3., 1., 1.)};
  auto mirrored = scaled;
  mirrored[0] = -mirrored[0];
  const std::array<BopGeometryDraw, 3> draws{{
      {1u, 0, 6, baseline, false}, {2u, 0, 6, scaled, false}, {3u, 0, 6, mirrored, false}}};
  const auto result = buildBopGeometry(shape, faces, draws);
  ASSERT_EQ(result.models.size(), 3u);
  ASSERT_EQ(result.instances.size(), 3u);
  EXPECT_EQ(result.models[2].indices, (std::vector<uint32_t>{0, 2, 1, 1, 2, 3}));
  const auto rosFromRenderer = robotics::rendererToRosTransform(1.);
  for (size_t instance = 0; instance < draws.size(); ++instance) {
    const auto& model = result.models[instance];
    const auto& pose = result.instances[instance].worldFromModel;
    checkRigid(pose);
    for (size_t vertex = 0; vertex < shape.size(); ++vertex) {
      const auto actual = pose * glm::dvec4(model.positionsMeters[vertex], 1.);
      const auto target = rosFromRenderer * draws[instance].rendererFromPrimitive *
                          glm::dvec4(shape[vertex].position, 1.);
      near(glm::dvec3(actual), glm::dvec3(target));
    }
    const auto first = model.positionsMeters[model.indices[0]];
    const auto second = model.positionsMeters[model.indices[1]];
    const auto third = model.positionsMeters[model.indices[2]];
    EXPECT_GT(glm::dot(glm::cross(second - first, third - first), model.normals[0]), 0.);
  }
}

TEST(BopModelGeometry, RejectsInvalidGeometryBeforePublication) {
  const auto build = [](const BopGeometryDraw& draw, std::span<const uint32_t> indices = faces) {
    return buildBopGeometry(shape, indices, std::span(&draw, 1));
  };
  EXPECT_THROW((void)build({.firstIndex = 0, .indexCount = 3}), std::invalid_argument);
  EXPECT_THROW((void)build({.instanceId = 1, .firstIndex = 0, .indexCount = 4}), std::invalid_argument);
  EXPECT_THROW((void)build({.instanceId = 1, .firstIndex = 6, .indexCount = 3}), std::invalid_argument);
  auto collapsed = glm::dmat4(1.);
  collapsed[2][2] = 0.;
  EXPECT_THROW((void)build({1, 0, 3, collapsed}), std::invalid_argument);
  const std::array<uint32_t, 3> badIndex{0, 1, 25};
  EXPECT_THROW((void)build({1, 0, 3}, badIndex), std::invalid_argument);
  auto invalid = glm::dmat4(1.);
  invalid[0][3] = 1.;
  EXPECT_THROW((void)build({1, 0, 3, invalid}), std::invalid_argument);
}

TEST(BopModelGeometry, WritesMillimeterMeshAndExactDiameter) {
  std::vector<geometry::Vertex> points{
      {.position = {-1.f, 0.f, 0.f}}, {.position = {1.f, 0.f, 0.f}}, {.position = {0.f, 1.5f, 0.f}}};
  std::vector<uint32_t> indices{0, 1, 2};
  for (uint32_t i = 0; i < 80; ++i) {
    points.push_back({.position = {float(i) / 160.f - .25f, .5f, 0.f}});
    indices.insert(indices.end(), {0, 1, i + 3});
  }
  const std::array<BopGeometryDraw, 1> draws{{{7, 0, static_cast<uint32_t>(indices.size())}}};
  const auto result = buildBopGeometry(points, indices, draws);
  const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto folder = std::filesystem::path(testing::TempDir()) / ("container-bop-geometry-" + std::to_string(token));
  struct RemoveFiles {
    std::filesystem::path folder;
    ~RemoveFiles() {
      std::error_code ignore;
      for (const auto* path : {"bop/models/obj_000001.ply", "bop-geometry.json", "bop/models", "bop", ""})
        std::filesystem::remove(folder / path, ignore);
    }
  } cleanup{folder};

  ASSERT_NO_THROW(writeBopGeometry(result, folder));
  std::ifstream input(folder / "bop-geometry.json");
  ASSERT_TRUE(input);
  const auto document = nlohmann::json::parse(input);
  EXPECT_EQ(document["schema"], "container.bop-geometry");
  EXPECT_EQ(document["frameMaskPattern"], "bop/frame-%08d.json");
  EXPECT_EQ(document["instances"][0]["worldFromModel"][3],
      (nlohmann::json::array({0., 0., .75, 1.})));
  const auto& record = document["models"][0];
  EXPECT_EQ(record["mesh"], "bop/models/obj_000001.ply");
  const auto& info = record["modelsInfo"];
  EXPECT_DOUBLE_EQ(info["diameter"].get<double>(), 2000.);
  EXPECT_DOUBLE_EQ(info["size_x"].get<double>(), 2000.);
  EXPECT_DOUBLE_EQ(info["size_z"].get<double>(), 1500.);
  EXPECT_DOUBLE_EQ(info["min_x"].get<double>(), -1000.);
  EXPECT_DOUBLE_EQ(info["min_z"].get<double>(), -750.);

  std::ifstream ply(folder / "bop/models/obj_000001.ply");
  ASSERT_TRUE(ply);
  std::string line;
  while (std::getline(ply, line) && line != "end_header") {}
  ASSERT_EQ(line, "end_header");
  glm::dvec3 first{};
  ply >> first.x >> first.y >> first.z;
  near(first, {-1000., 0., -750.});
}

} // namespace
