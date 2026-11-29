#include "Container/renderer/bim/MeasurementRegionBoxGizmo.h"

#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/matrix.hpp>
#include <glm/trigonometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace container::renderer {
namespace {

std::optional<glm::dvec3> UnprojectBoxPointer(glm::dvec2 pointer, double depth,
    glm::dvec2 extent, const glm::dmat4& inverseViewProjection) {
  const glm::dvec2 unit = pointer / extent;
  const auto world = inverseViewProjection * glm::dvec4(unit.x * 2.0 - 1.0, 1.0 - unit.y * 2.0, depth, 1.0);
  if (!std::isfinite(world.w) || world.w == 0.0) return std::nullopt;
  const glm::dvec3 point = glm::dvec3(world) / world.w;
  if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z)) return std::nullopt;
  return point;
}

std::optional<glm::dvec2> BoxPointerGain(const glm::dmat4& viewProjection, glm::dvec2 extent,
    glm::dvec3 anchor, glm::dvec3 direction) {
  const auto clip = viewProjection * glm::dvec4(anchor, 1.0);
  const auto derivative = viewProjection * glm::dvec4(direction, 0.0);
  const glm::dvec2 tangent = (glm::dvec2(derivative) - glm::dvec2(clip) * (derivative.w / clip.w)) /
      clip.w * extent * glm::dvec2(0.5, -0.5);
  const double lengthSquared = glm::dot(tangent, tangent);
  if (!std::isfinite(lengthSquared) || lengthSquared <= std::numeric_limits<double>::epsilon())
    return std::nullopt;
  return tangent / lengthSquared;
}

} // namespace

std::optional<MeasurementRegionBoxGizmo> BuildMeasurementRegionBoxGizmo(const MeasurementRegionBox& box) {
  const auto axes = MeasurementRegionBoxAxes(box);
  if (!axes) return std::nullopt;
  MeasurementRegionBoxGizmo gizmo{.axes = *axes};
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    const glm::dvec3 offset = (*axes)[axis] * (box.dimensions[axis] * 0.5);
    gizmo.faceCenters[axis * 2] = box.center - offset;
    gizmo.faceCenters[axis * 2 + 1] = box.center + offset;
    const auto first = (axis + 1) % 3;
    const auto second = (axis + 2) % 3;
    const double radius = 0.65 * std::hypot(box.dimensions[first], box.dimensions[second]);
    gizmo.rotationRadials[axis] = glm::normalize((*axes)[first] + (*axes)[second]) * radius;
  }
  return gizmo;
}

std::optional<MeasurementRegionBoxDrag> BeginMeasurementRegionBoxDrag(
    const MeasurementRegionBox& box, const glm::dmat4& viewProjection,
    glm::dvec2 framebufferExtent, glm::dvec2 pointer, double radiusPixels) {
  const auto gizmo = BuildMeasurementRegionBoxGizmo(box);
  if (!gizmo || !std::isfinite(radiusPixels) || radiusPixels <= 0.0) return std::nullopt;
  using Handle = MeasurementRegionBoxDrag::Handle;
  std::optional<MeasurementRegionBoxDrag> nearest;
  double nearestSquared = radiusPixels * radiusPixels;
  const auto consider = [&](glm::dvec3 anchor, Handle handle, uint32_t axis, double sign, glm::dvec3 direction) {
    const auto projected = ProjectMeasurementPoint(viewProjection, framebufferExtent, anchor);
    if (!projected) return;
    const glm::dvec2 delta = pointer - projected->screenPixels;
    const double squared = glm::dot(delta, delta);
    if (!std::isfinite(squared) || squared >= nearestSquared) return;
    const auto gain = handle == Handle::Center ? std::optional{glm::dvec2(0.0)} :
        BoxPointerGain(viewProjection, framebufferExtent, anchor, direction);
    if (!gain) return;
    nearestSquared = squared;
    nearest = MeasurementRegionBoxDrag{.initial = box, .axes = gizmo->axes,
        .framebufferExtent = framebufferExtent, .origin = pointer, .pointerGain = *gain,
        .depth = projected->depth, .sign = sign, .axis = axis, .handle = handle};
  };
  consider(box.center, Handle::Center, 0, 1.0, {});
  for (uint32_t axis = 0; axis < 3; ++axis) {
    consider(gizmo->faceCenters[axis * 2], Handle::Face, axis, -1.0, -gizmo->axes[axis]);
    consider(gizmo->faceCenters[axis * 2 + 1], Handle::Face, axis, 1.0, gizmo->axes[axis]);
    consider(box.center + gizmo->rotationRadials[axis], Handle::Rotation, axis, 1.0,
             glm::cross(gizmo->axes[axis], gizmo->rotationRadials[axis]));
  }
  if (nearest && nearest->handle == Handle::Center)
    nearest->inverseViewProjection = glm::inverse(viewProjection);
  return nearest;
}

std::optional<MeasurementRegionBox> UpdateMeasurementRegionBoxDrag(
    const MeasurementRegionBoxDrag& drag, glm::dvec2 pointer) {
  auto box = drag.initial;
  if (pointer == drag.origin) return box;
  using Handle = MeasurementRegionBoxDrag::Handle;
  if (drag.handle == Handle::Center) {
    const auto start = UnprojectBoxPointer(drag.origin, drag.depth, drag.framebufferExtent, drag.inverseViewProjection);
    const auto end = UnprojectBoxPointer(pointer, drag.depth, drag.framebufferExtent, drag.inverseViewProjection);
    if (!start || !end) return std::nullopt;
    box.center += *end - *start;
  } else {
    const double delta = glm::dot(pointer - drag.origin, drag.pointerGain);
    if (!std::isfinite(delta) || drag.axis >= 3u) return std::nullopt;
    if (drag.handle == Handle::Face) {
      const double minimum = std::max(box.dimensions[drag.axis] * 1e-6, std::numeric_limits<double>::min());
      const double dimension = std::max(box.dimensions[drag.axis] + delta, minimum);
      box.center += drag.axes[drag.axis] * (drag.sign * (dimension - box.dimensions[drag.axis]) * 0.5);
      box.dimensions[drag.axis] = dimension;
    } else {
      glm::dvec3 axis(0.0);
      axis[drag.axis] = 1.0;
      const double turn = std::remainder(delta, glm::radians(360.0));
      const auto orientation = glm::normalize(glm::quat_cast(drag.axes) * glm::angleAxis(turn, axis));
      box.rotationDegrees = glm::degrees(glm::eulerAngles(orientation));
    }
  }
  if (!MeasurementRegionBoxAxes(box)) return std::nullopt;
  return box;
}

} // namespace container::renderer
