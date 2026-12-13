#pragma once

#include "Container/renderer/core/RenderDisplay.h"
#include <glm/glm.hpp>

#include <cstdint>

namespace container::renderer {

struct FrameTransformGizmoState {
  bool visible{false};
  ViewportTool tool{};
  TransformSpace transformSpace{};
  TransformAxis activeAxis{};
  glm::vec3 origin{0.0f};
  float scale{1.0f};
  glm::vec3 axisX{1.0f, 0.0f, 0.0f};
  float radius{1.0f};
  glm::vec3 axisY{0.0f, 1.0f, 0.0f};
  float padding0{0.0f};
  glm::vec3 axisZ{0.0f, 0.0f, 1.0f};
  float padding1{0.0f};
};

}  // namespace container::renderer
