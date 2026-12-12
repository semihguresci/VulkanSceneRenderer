#pragma once

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <cstddef>
#include <type_traits>

namespace container::geometry {

struct Vertex {
  glm::vec3 position{};
  glm::vec3 color{1.0f, 1.0f, 1.0f};
  glm::vec2 texCoord{0.0f, 0.0f};
  glm::vec2 texCoord1{0.0f, 0.0f};
  glm::vec3 normal{0.0f, 1.0f, 0.0f};
  glm::vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f};
  float colorAlpha{1.0f};
};

static_assert(std::is_standard_layout_v<Vertex>);
static_assert(offsetof(Vertex, position) == 0);
static_assert(offsetof(Vertex, color) == 12);
static_assert(offsetof(Vertex, texCoord) == 24);
static_assert(offsetof(Vertex, texCoord1) == 32);
static_assert(offsetof(Vertex, normal) == 40);
static_assert(offsetof(Vertex, tangent) == 52);
static_assert(offsetof(Vertex, colorAlpha) == 68);
static_assert(sizeof(Vertex) == 72);

}  // namespace container::geometry

