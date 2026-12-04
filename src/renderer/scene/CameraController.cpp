#include "Container/renderer/scene/CameraController.h"
#include "Container/ecs/World.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/InputManager.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/SceneGraph.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <glm/gtc/quaternion.hpp>

namespace container::renderer {

using container::gpu::CameraData;

namespace {

float viewportAspectRatio(VkExtent2D extent) {
  return extent.width > 0 && extent.height > 0
             ? static_cast<float>(extent.width) /
                   static_cast<float>(extent.height)
             : 1.0f;
}

container::ui::TransformControls decomposeTransform(const glm::mat4 &matrix) {
  container::ui::TransformControls controls{};
  controls.position = glm::vec3(matrix[3]);

  glm::mat3 rotationMatrix{};
  for (int axis = 0; axis < 3; ++axis) {
    const glm::dvec3 basis{matrix[axis]};
    const double length = glm::length(basis);
    // Use the actual column length for orientation. An editing floor here
    // distorted rotations and enlarged valid small imported transforms.
    controls.scale[axis] = length > 0.0 ? static_cast<float>(length) : 1e-6f;
    rotationMatrix[axis] = length > 0.0
        ? glm::vec3{basis / length} : glm::vec3{glm::mat3{1.0f}[axis]};
  }
  if (glm::determinant(rotationMatrix) < 0.0f) {
    controls.scale.x *= -1.0f;
    rotationMatrix[0] *= -1.0f;
  }

  controls.rotationDegrees = glm::degrees(
      glm::eulerAngles(glm::normalize(glm::quat_cast(rotationMatrix))));
  return controls;
}

glm::mat4 composeTransform(const container::ui::TransformControls &controls) {
  glm::vec3 safeScale = controls.scale;
  // Move/Rotate must preserve imported magnitudes and reflection signs. The
  // scale widgets enforce their own limits when a scale component is edited.
  for (int axis = 0; axis < 3; ++axis)
    if (safeScale[axis] == 0.0f)
      safeScale[axis] = std::copysign(1e-6f, safeScale[axis]);
  glm::mat4 transform = glm::translate(glm::mat4(1.0f), controls.position);
  transform *=
      glm::mat4_cast(glm::quat(glm::radians(controls.rotationDegrees)));
  transform = glm::scale(transform, safeScale);
  return transform;
}

float selectedNodeRadius(const container::scene::SceneManager *sceneManager) {
  if (sceneManager && sceneManager->modelBounds().valid) {
    return std::max(0.25f, sceneManager->modelBounds().radius * 0.10f);
  }
  return 1.0f;
}

CameraController::SceneViewBounds sceneViewBoundsFromSceneManager(
    const container::scene::SceneManager *sceneManager) {
  if (sceneManager == nullptr || !sceneManager->modelBounds().valid) {
    return {};
  }

  const auto &bounds = sceneManager->modelBounds();
  return {
      .min = bounds.min,
      .max = bounds.max,
      .valid = true,
  };
}

void copyCameraPose(container::scene::BaseCamera &target,
                    const container::scene::BaseCamera &source) {
  target.setPosition(source.position());
  target.setYawPitch(source.yawDegrees(), source.pitchDegrees());
  target.setScale(source.scale());
}

struct CameraAngles {
  float yawDegrees{0.0f};
  float pitchDegrees{0.0f};
};

CameraAngles cameraAnglesFromForward(glm::vec3 forward) {
  const float length = glm::length(forward);
  if (!std::isfinite(length) || length <= 0.0001f) {
    return {};
  }
  forward /= length;
  return {glm::degrees(std::atan2(-forward.z, forward.x)),
          glm::degrees(std::asin(std::clamp(forward.y, -1.0f, 1.0f)))};
}

glm::vec3 presetForward(container::ui::CameraViewPreset preset) {
  using container::ui::CameraViewPreset;
  switch (preset) {
  case CameraViewPreset::Back:
    return {0.0f, 0.0f, 1.0f};
  case CameraViewPreset::Right:
    return {-1.0f, 0.0f, 0.0f};
  case CameraViewPreset::Left:
    return {1.0f, 0.0f, 0.0f};
  case CameraViewPreset::Top:
    return {0.0f, -1.0f, 0.0f};
  case CameraViewPreset::Bottom:
    return {0.0f, 1.0f, 0.0f};
  case CameraViewPreset::Front:
    return {0.0f, 0.0f, -1.0f};
  }
  return {0.0f, 0.0f, -1.0f};
}

bool finiteVec3(const glm::vec3 &value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

float smoothStep(float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

float lerpAngleDegrees(float from, float to, float t) {
  const float delta = std::remainder(to - from, 360.0f);
  return from + delta * t;
}

} // namespace

CameraController::CameraController(
    std::shared_ptr<container::gpu::VulkanDevice> device,
    container::gpu::AllocationManager &allocationManager,
    container::gpu::SwapChainManager &swapChainManager,
    container::scene::SceneGraph &sceneGraph,
    container::scene::SceneManager *sceneManager,
    container::renderer::SceneController *sceneController,
    container::ecs::World &world,
    container::window::InputManager &inputManager)
    : device_(std::move(device)), allocationManager_(allocationManager),
      swapChainManager_(swapChainManager), sceneGraph_(sceneGraph),
      sceneManager_(sceneManager), sceneController_(sceneController),
      world_(world), inputManager_(inputManager) {}

void CameraController::createCamera() {
  auto perspective = std::make_unique<container::scene::PerspectiveCamera>();
  camera_ = std::move(perspective);
  inputManager_.setCamera(camera_.get());
  inputManager_.setMouseSensitivity(0.10f);
  resetCameraForScene();
}

void CameraController::resetCameraForScene() {
  resetCameraForBounds(sceneViewBoundsFromSceneManager(sceneManager_));
}

void CameraController::resetCameraForBounds(const SceneViewBounds &bounds,
                                            bool allowInteriorView) {
  if (!camera_)
    return;
  cancelViewAnimation();
  camera_->setScale(glm::vec3(1.0f));
  inputManager_.setMoveSpeed(kDefaultMoveSpeed);

  float farPlane = kDefaultFarPlane;
  bool hasBounds = false;
  glm::vec3 boundsCenter{0.0f};
  float boundsRadius = 1.0f;
  glm::vec3 boundsMin{0.0f};
  glm::vec3 boundsMax{0.0f};
  glm::vec3 boundsSize{0.0f};

  if (bounds.valid) {
    boundsMin = glm::min(bounds.min, bounds.max);
    boundsMax = glm::max(bounds.min, bounds.max);
    boundsSize = boundsMax - boundsMin;
    boundsCenter = (boundsMin + boundsMax) * 0.5f;
    const float computedRadius = glm::length(boundsSize) * 0.5f;
    if (std::isfinite(computedRadius) && computedRadius > 0.0f) {
      hasBounds = true;
      boundsRadius = std::max(0.25f, computedRadius);
    }
  }

  if (hasBounds) {
    farPlane =
        std::max(farPlane, glm::length(boundsCenter) + boundsRadius * 4.0f);
  }
  setCameraNearFar(kDefaultNearPlane, farPlane);

  if (hasBounds) {
    // For hall-like scenes (e.g. Sponza), start inside the volume looking down
    // the longest horizontal axis. For roughly cubic scenes, fall back to the
    // default three-quarter overview.
    const bool xIsLong = boundsSize.x >= boundsSize.z;
    const float longExtent = xIsLong ? boundsSize.x : boundsSize.z;
    const float crossExtent = xIsLong ? boundsSize.z : boundsSize.x;
    const bool hallLike = allowInteriorView &&
                          longExtent > 1.25f * crossExtent &&
                          longExtent > 1.5f * boundsSize.y;

    if (hallLike) {
      // RH: front.x = cos(yaw)cos(pitch), front.z = -sin(yaw)cos(pitch).
      // Look +X => yaw = 0; -X => 180; -Z => 90; +Z => -90.
      const float yaw = xIsLong ? 180.0f : 90.0f;
      camera_->setYawPitch(yaw, 0.0f);
      const float eyeHeight = boundsMin.y + boundsSize.y * 0.32f;
      const float endInset = longExtent * 0.10f;
      glm::vec3 eye = boundsCenter;
      eye.y = eyeHeight;
      if (xIsLong) {
        eye.x = boundsMax.x - endInset;
      } else {
        eye.z = boundsMax.z - endInset;
      }
      camera_->setPosition(eye);
    } else {
      camera_->setYawPitch(kDefaultYaw, kDefaultPitch);
      const float distance = boundsRadius * 2.5f + kDefaultNearPlane;
      const glm::vec3 front = camera_->frontVector();
      camera_->setPosition(boundsCenter - front * distance);
    }
    inputManager_.setMoveSpeed(
        std::max(kDefaultMoveSpeed,
                 hallLike ? longExtent * 0.08f : boundsRadius * 0.5f));
  } else {
    camera_->setYawPitch(90.0f, 0.0f);
    camera_->setPosition(glm::vec3(0.0f, 0.0f, 3.0f));
  }

  syncOrthographicViewHeight(
      ViewPivot{boundsCenter, std::max(boundsRadius, 0.25f), hasBounds});
}

CameraController::ViewPivot
CameraController::resolveViewPivot(uint32_t nodeIndex) const {
  if (sceneGraph_.isNodeRetired(nodeIndex)) return {};
  if (selectionPivotOverride_ && selectionPivotOverride_->valid) {
    return ViewPivot{selectionPivotOverride_->center,
                     std::max(selectionPivotOverride_->radius, 0.25f), true};
  }

  if (nodeIndex != container::scene::SceneGraph::kInvalidNode) {
    if (sceneController_) {
      const uint64_t sceneRevision = sceneGraph_.revision();
      const uint64_t objectRevision = sceneController_->objectDataRevision();
      if (cachedNodePivotIndex_ == nodeIndex &&
          cachedNodePivotSceneRevision_ == sceneRevision &&
          cachedNodePivotObjectRevision_ == objectRevision) {
        if (cachedNodePivot_.valid) {
          return cachedNodePivot_;
        }
      } else {
        const SceneNodeWorldBounds bounds =
            sceneController_->nodeWorldBounds(nodeIndex);
        cachedNodePivotIndex_ = nodeIndex;
        cachedNodePivotSceneRevision_ = sceneRevision;
        cachedNodePivotObjectRevision_ = objectRevision;
        cachedNodePivot_ =
            bounds.valid
                ? ViewPivot{bounds.center, std::max(bounds.radius, 0.25f),
                            true}
                : ViewPivot{};
        if (cachedNodePivot_.valid) {
          return cachedNodePivot_;
        }
      }
    }
    if (const auto *node = sceneGraph_.getNode(nodeIndex)) {
      return ViewPivot{glm::vec3(node->worldTransform[3]),
                       selectedNodeRadius(sceneManager_), true};
    }
  }

  if (sceneManager_ && sceneManager_->modelBounds().valid) {
    const auto &bounds = sceneManager_->modelBounds();
    return ViewPivot{bounds.center, std::max(bounds.radius, 0.25f), true};
  }

  if (camera_) {
    return ViewPivot{camera_->position() + camera_->frontVector() * 5.0f, 1.0f,
                     true};
  }

  return {};
}

float CameraController::viewPlaneNavigationSpeed(uint32_t nodeIndex,
                                                 float speedScale) const {
  const ViewPivot pivot = resolveViewPivot(nodeIndex);
  float viewScale =
      pivot.valid ? glm::length(camera_->position() - pivot.center)
                  : std::max(inputManager_.moveSpeed(), kDefaultMoveSpeed);
  if (const auto *orthographic =
          dynamic_cast<const container::scene::OrthographicCamera *>(
              camera_.get())) {
    viewScale = orthographic->viewHeight();
  }
  return std::max(viewScale, 1.0f) * 0.0015f *
         std::max(speedScale, 0.01f);
}

void CameraController::lookAt(const glm::vec3 &target) {
  if (!camera_) {
    return;
  }

  glm::vec3 forward = target - camera_->position();
  const float length = glm::length(forward);
  if (length <= 0.0001f) {
    return;
  }
  forward /= length;

  const float pitchDegrees =
      glm::degrees(std::asin(std::clamp(forward.y, -1.0f, 1.0f)));
  const float yawDegrees = glm::degrees(std::atan2(-forward.z, forward.x));
  camera_->setYawPitch(yawDegrees, pitchDegrees);
}

void CameraController::setCameraNearFar(float nearPlane, float farPlane) {
  if (auto *perspective =
          dynamic_cast<container::scene::PerspectiveCamera *>(camera_.get())) {
    perspective->setNearFar(nearPlane, farPlane);
  } else if (auto *orthographic =
                 dynamic_cast<container::scene::OrthographicCamera *>(
                     camera_.get())) {
    orthographic->setNearFar(nearPlane, farPlane);
  }
}

void CameraController::syncOrthographicViewHeight(const ViewPivot &pivot) {
  auto *orthographic =
      dynamic_cast<container::scene::OrthographicCamera *>(camera_.get());
  if (!orthographic) {
    return;
  }

  const float viewHeight =
      pivot.valid ? std::max(0.25f, pivot.radius * 2.4f) : 10.0f;
  orthographic->setViewHeight(viewHeight);
}

void CameraController::cancelViewAnimation() { viewAnimation_.active = false; }

void CameraController::frameNodeOrScene(uint32_t nodeIndex) {
  if (sceneGraph_.isNodeRetired(nodeIndex)) return;
  if (!camera_) {
    return;
  }
  cancelViewAnimation();

  const ViewPivot pivot = resolveViewPivot(nodeIndex);
  if (!pivot.valid) {
    resetCameraForScene();
    return;
  }

  const float distance = std::max(kDefaultNearPlane * 4.0f,
                                  pivot.radius * 2.5f + kDefaultNearPlane);
  camera_->setPosition(pivot.center - camera_->frontVector() * distance);
  lookAt(pivot.center);
  syncOrthographicViewHeight(pivot);
  inputManager_.setMoveSpeed(std::max(kDefaultMoveSpeed, pivot.radius * 0.5f));
}

void CameraController::orbit(uint32_t nodeIndex, float deltaX, float deltaY,
                             float sensitivityScale) {
  if (!camera_ || (deltaX == 0.0f && deltaY == 0.0f)) {
    return;
  }
  cancelViewAnimation();

  const ViewPivot pivot = resolveViewPivot(nodeIndex);
  if (!pivot.valid) {
    return;
  }

  const float distance =
      std::max(glm::length(camera_->position() - pivot.center),
               kDefaultNearPlane * 4.0f);
  const float sensitivity = 0.20f * std::max(sensitivityScale, 0.01f);
  camera_->setYawPitch(camera_->yawDegrees() + deltaX * sensitivity,
                       camera_->pitchDegrees() + deltaY * sensitivity);
  camera_->setPosition(pivot.center - camera_->frontVector() * distance);
  lookAt(pivot.center);
}

void CameraController::pan(uint32_t nodeIndex, float deltaX, float deltaY,
                           float speedScale) {
  if (!camera_ || (deltaX == 0.0f && deltaY == 0.0f)) {
    return;
  }
  cancelViewAnimation();

  const float speed = viewPlaneNavigationSpeed(nodeIndex, speedScale);
  const glm::vec3 front = camera_->frontVector();
  const glm::vec3 up = camera_->upVector(front);
  const glm::vec3 right = camera_->rightVector(front, up);
  camera_->move(-right, deltaX * speed);
  camera_->move(-up, deltaY * speed);
}

void CameraController::moveInViewPlane(uint32_t nodeIndex, float deltaRight,
                                       float deltaUp, float speedScale) {
  if (!camera_ || (deltaRight == 0.0f && deltaUp == 0.0f)) {
    return;
  }
  cancelViewAnimation();

  const float speed = viewPlaneNavigationSpeed(nodeIndex, speedScale);
  const glm::vec3 front = camera_->frontVector();
  const glm::vec3 up = camera_->upVector(front);
  const glm::vec3 right = camera_->rightVector(front, up);
  camera_->move(right, deltaRight * speed);
  camera_->move(up, deltaUp * speed);
}

bool CameraController::panPointToNdc(const glm::vec3 &point, glm::dvec2 target, float aspect) {
  if (!camera_) return false;

  const glm::dmat4 projection(camera_->projectionMatrix(aspect));
  const glm::dmat4 view(camera_->viewMatrix());
  const glm::dvec4 clip = projection * view * glm::dvec4(point, 1.0);
  if (!(clip.w > 0.0 && clip.z >= 0.0 && clip.z <= clip.w)) return false;

  // At constant view depth, changing the camera's right/up position changes only clip X/Y.
  const glm::dvec2 offset = (glm::dvec2(clip) - target * clip.w) /
                            glm::dvec2(projection[0][0], projection[1][1]);
  const glm::dmat3 viewAxes = glm::transpose(glm::dmat3(view));
  const glm::dvec3 position = glm::dvec3(camera_->position()) + offset.x * viewAxes[0] + offset.y * viewAxes[1];
  constexpr double maxPosition = std::numeric_limits<float>::max();
  if (!glm::all(glm::lessThanEqual(glm::abs(position), glm::dvec3(maxPosition)))) return false;

  cancelViewAnimation();
  camera_->setPosition(glm::vec3(position));
  return true;
}

void CameraController::dolly(uint32_t nodeIndex, float wheelSteps,
                             float speedScale) {
  if (!camera_ || wheelSteps == 0.0f) {
    return;
  }
  cancelViewAnimation();

  if (auto *orthographic =
          dynamic_cast<container::scene::OrthographicCamera *>(camera_.get())) {
    const float exponent = wheelSteps * std::max(speedScale, 0.01f);
    const float nextHeight =
        std::clamp(orthographic->viewHeight() * std::pow(0.85f, exponent),
                   0.001f, kDefaultFarPlane * 100.0f);
    orthographic->setViewHeight(nextHeight);
    return;
  }

  const ViewPivot pivot = resolveViewPivot(nodeIndex);
  float navigationScale = std::max(inputManager_.moveSpeed(),
                                   kDefaultMoveSpeed);
  if (pivot.valid) {
    navigationScale =
        std::max(navigationScale,
                 std::max(glm::length(camera_->position() - pivot.center),
                          pivot.radius));
  }
  const float distance =
      wheelSteps * navigationScale * std::max(speedScale, 0.01f) * 0.25f;
  camera_->move(camera_->frontVector(), distance);
}

void CameraController::adjustMoveSpeed(float wheelSteps) {
  if (wheelSteps == 0.0f) {
    return;
  }

  const float multiplier = std::pow(1.15f, wheelSteps);
  const float nextSpeed =
      std::clamp(inputManager_.moveSpeed() * multiplier, 0.001f, 100000.0f);
  inputManager_.setMoveSpeed(nextSpeed);
}

float CameraController::moveSpeed() const { return inputManager_.moveSpeed(); }

void CameraController::setSelectionPivotOverride(NavigationPivot pivot) {
  if (pivot.valid) {
    pivot.radius = std::max(pivot.radius, 0.25f);
    selectionPivotOverride_ = pivot;
  } else {
    clearSelectionPivotOverride();
  }
}

void CameraController::clearSelectionPivotOverride() {
  selectionPivotOverride_.reset();
}

bool CameraController::isOrthographic() const {
  return dynamic_cast<const container::scene::OrthographicCamera *>(
             camera_.get()) != nullptr;
}

void CameraController::setOrthographic(uint32_t nodeIndex, bool enabled) {
  if (!camera_ || enabled == isOrthographic()) {
    return;
  }

  float nearPlane = kDefaultNearPlane;
  float farPlane = kDefaultFarPlane;
  if (const auto *perspective =
          dynamic_cast<const container::scene::PerspectiveCamera *>(
              camera_.get())) {
    perspectiveFieldOfViewDegrees_ = perspective->fieldOfViewDegrees();
    nearPlane = perspective->nearPlane();
    farPlane = perspective->farPlane();
  } else if (const auto *orthographic =
                 dynamic_cast<const container::scene::OrthographicCamera *>(
                     camera_.get())) {
    nearPlane = orthographic->nearPlane();
    farPlane = orthographic->farPlane();
  }

  std::unique_ptr<container::scene::BaseCamera> replacement;
  if (enabled) {
    auto orthographic = std::make_unique<container::scene::OrthographicCamera>();
    orthographic->setNearFar(nearPlane, farPlane);
    copyCameraPose(*orthographic, *camera_);
    replacement = std::move(orthographic);
  } else {
    auto perspective = std::make_unique<container::scene::PerspectiveCamera>();
    perspective->setFieldOfView(perspectiveFieldOfViewDegrees_);
    perspective->setNearFar(nearPlane, farPlane);
    copyCameraPose(*perspective, *camera_);
    replacement = std::move(perspective);
  }

  camera_ = std::move(replacement);
  inputManager_.setCamera(camera_.get());
  syncOrthographicViewHeight(resolveViewPivot(nodeIndex));
}

void CameraController::toggleProjectionMode(uint32_t nodeIndex) {
  const auto current = captureViewpointProjection();
  if (!current) return;

  const ViewPivot pivot = resolveViewPivot(nodeIndex);
  const double depth = glm::dot(glm::dvec3(pivot.center) - glm::dvec3(camera_->position()),
                                glm::dvec3(camera_->frontVector()));
  container::ui::ViewpointProjectionState next{
      .orthographic = !current->orthographic,
      .verticalFieldOfViewDegrees = 0.0f,
      .orthographicViewHeight = 0.0f,
      .aspectRatio = current->aspectRatio};
  if (pivot.valid && std::isfinite(depth) && depth > 0.0) {
    // Match the visible height on the plane through the pivot, even when it is off-axis.
    if (next.orthographic) {
      const double halfFov = glm::radians(static_cast<double>(current->verticalFieldOfViewDegrees)) * 0.5;
      const double height = 2.0 * depth * std::tan(halfFov);
      if (height > 0.0 && height < std::numeric_limits<float>::max())
        next.orthographicViewHeight = static_cast<float>(height);
    } else {
      next.verticalFieldOfViewDegrees = static_cast<float>(
          glm::degrees(2.0 * std::atan2(current->orthographicViewHeight * 0.5, depth)));
    }
    if (restoreViewpointProjection(nodeIndex, next)) return;
  }
  setOrthographic(nodeIndex, next.orthographic);
}

std::optional<container::ui::ViewpointProjectionState>
CameraController::captureViewpointProjection() const {
  const float aspect = viewportAspectRatio(swapChainManager_.extent());
  if (const auto *camera =
          dynamic_cast<const container::scene::OrthographicCamera *>(
              camera_.get())) {
    return container::ui::ViewpointProjectionState{
        .orthographic = true,
        .orthographicViewHeight = camera->viewHeight(),
        .aspectRatio = aspect};
  }
  if (const auto *camera =
          dynamic_cast<const container::scene::PerspectiveCamera *>(
              camera_.get())) {
    return container::ui::ViewpointProjectionState{
        .verticalFieldOfViewDegrees = camera->fieldOfViewDegrees(),
        .aspectRatio = aspect};
  }
  return std::nullopt;
}

bool CameraController::restoreViewpointProjection(
    uint32_t nodeIndex,
    const container::ui::ViewpointProjectionState &projection) {
  if (!camera_ || !std::isfinite(projection.aspectRatio) ||
      projection.aspectRatio <= 0.0f)
    return false;

  const float aspect = viewportAspectRatio(swapChainManager_.extent());
  // Keep the entire authored frustum visible when our viewport is narrower.
  const double fit =
      std::max(1.0, static_cast<double>(projection.aspectRatio) / aspect);
  if (projection.orthographic) {
    const double height =
        static_cast<double>(projection.orthographicViewHeight) * fit;
    if (!std::isfinite(height) || height <= 0.0 ||
        height * std::max(1.0f, aspect) >= std::numeric_limits<float>::max())
      return false;
    setOrthographic(nodeIndex, true);
    auto &camera = static_cast<container::scene::OrthographicCamera &>(*camera_);
    camera.setViewHeight(static_cast<float>(height));
  } else {
    const double fov = projection.verticalFieldOfViewDegrees;
    if (!std::isfinite(fov) || fov <= 0.0 || fov >= 180.0)
      return false;
    const double fittedFov =
        fit > 1.0
            ? glm::degrees(2.0 * std::atan(std::tan(glm::radians(fov) * 0.5) * fit))
            : fov;
    const float degrees =
        std::min(static_cast<float>(fittedFov), std::nextafter(180.0f, 0.0f));
    const float tangent = std::tan(glm::radians(degrees) * 0.5f);
    if (tangent <= 0.0f || !std::isfinite(1.0f / tangent) ||
        !std::isfinite(1.0f / (aspect * tangent)))
      return false;
    setOrthographic(nodeIndex, false);
    auto &camera = static_cast<container::scene::PerspectiveCamera &>(*camera_);
    camera.setFieldOfView(degrees);
    perspectiveFieldOfViewDegrees_ = degrees;
  }
  cancelViewAnimation();
  return true;
}

void CameraController::setViewPreset(uint32_t nodeIndex,
                                     container::ui::CameraViewPreset preset) {
  if (!camera_) {
    return;
  }

  const ViewPivot pivot = resolveViewPivot(nodeIndex);
  if (!pivot.valid) {
    return;
  }

  float distance = glm::length(camera_->position() - pivot.center);
  if (!std::isfinite(distance) || distance <= kDefaultNearPlane * 4.0f) {
    distance = std::max(kDefaultNearPlane * 4.0f,
                        pivot.radius * 2.5f + kDefaultNearPlane);
  }

  const glm::vec3 forward = presetForward(preset);
  animateView(pivot.center - forward * distance, forward);
  syncOrthographicViewHeight(pivot);
  inputManager_.setMoveSpeed(std::max(kDefaultMoveSpeed, pivot.radius * 0.5f));
}

void CameraController::animateView(const glm::vec3 &targetPosition,
                                   const glm::vec3 &forward) {
  const CameraAngles angles = cameraAnglesFromForward(forward);
  viewAnimation_.active = true;
  viewAnimation_.startPosition = camera_->position();
  viewAnimation_.targetPosition = targetPosition;
  viewAnimation_.startYawDegrees = camera_->yawDegrees();
  viewAnimation_.startPitchDegrees = camera_->pitchDegrees();
  viewAnimation_.targetYawDegrees = angles.yawDegrees;
  viewAnimation_.targetPitchDegrees = angles.pitchDegrees;
  viewAnimation_.elapsedSeconds = 0.0f;
  viewAnimation_.durationSeconds = 0.22f;
}

void CameraController::setBimElevationView(
    uint32_t nodeIndex, const container::ui::BimElevationViewRequest &request,
    const SceneViewBounds &bimBounds, VkExtent2D viewportExtent) {
  if (!camera_) return;

  using container::ui::CameraViewPreset;
  CameraViewPreset preset = request.preset;
  if (preset == CameraViewPreset::Top || preset == CameraViewPreset::Bottom) {
    preset = CameraViewPreset::Front;
  }
  if (request.forceOrthographic) {
    setOrthographic(nodeIndex, true);
  }
  if (!bimBounds.valid || !finiteVec3(bimBounds.min) || !finiteVec3(bimBounds.max)) {
    setViewPreset(nodeIndex, preset);
    return;
  }

  const glm::dvec3 minimum{glm::min(bimBounds.min, bimBounds.max)};
  const glm::dvec3 maximum{glm::max(bimBounds.min, bimBounds.max)};
  const glm::dvec3 center = (minimum + maximum) * 0.5;
  const glm::dvec3 halfSpan = (maximum - minimum) * 0.5;
  const glm::vec3 forward = presetForward(preset);
  const glm::dvec3 right = glm::cross(glm::dvec3(forward), glm::dvec3(0.0, 1.0, 0.0));
  const double halfWidth = glm::dot(halfSpan, glm::abs(right));
  const double halfDepth = glm::dot(halfSpan, glm::abs(glm::dvec3(forward)));
  const double aspect = viewportAspectRatio(viewportExtent);
  const double viewHeight = std::max(0.25, 2.4 * std::max(halfSpan.y, halfWidth / aspect));
  const double radius = glm::length(halfSpan);
  const double clearance = std::max(kDefaultNearPlane * 4.0, radius * 0.25);
  double distance = halfDepth + clearance;
  auto *orthographic = dynamic_cast<container::scene::OrthographicCamera *>(camera_.get());
  const auto *perspective = dynamic_cast<const container::scene::PerspectiveCamera *>(camera_.get());
  const float currentNear = orthographic ? orthographic->nearPlane() : perspective->nearPlane();
  const float currentFar = orthographic ? orthographic->farPlane() : perspective->farPlane();
  // Keep the existing clipping range where it already covers the BIM bounds.
  const float nearPlane = std::isfinite(currentNear) && currentNear > 0.0f
                              ? std::min(currentNear, static_cast<float>(clearance * 0.5))
                              : kDefaultNearPlane;
  if (perspective) {
    const double halfFov = glm::radians(static_cast<double>(perspective->fieldOfViewDegrees()) * 0.5);
    distance += viewHeight / (2.0 * std::tan(halfFov));
  }
  const double farPlane = std::max<double>(std::isfinite(currentFar) ? currentFar : kDefaultFarPlane,
                                           distance + halfDepth + clearance);
  const glm::dvec3 position = center - glm::dvec3(forward) * distance;
  constexpr double maxCameraValue = std::numeric_limits<float>::max();
  if (!std::isfinite(distance) || distance < halfDepth + clearance ||
      farPlane >= maxCameraValue || viewHeight * std::max(1.0, aspect) >= maxCameraValue ||
      glm::any(glm::greaterThanEqual(glm::abs(position), glm::dvec3(maxCameraValue)))) {
    setViewPreset(nodeIndex, preset);
    return;
  }

  if (orthographic) {
    orthographic->setViewHeight(static_cast<float>(viewHeight));
  }
  setCameraNearFar(nearPlane, static_cast<float>(farPlane));
  animateView(glm::vec3(position), forward);
  inputManager_.setMoveSpeed(std::max(kDefaultMoveSpeed, static_cast<float>(radius * 0.5)));
}

void CameraController::updateViewAnimation(float deltaTime) {
  if (!camera_ || !viewAnimation_.active) {
    return;
  }

  viewAnimation_.elapsedSeconds += std::max(deltaTime, 0.0f);
  const float rawT = viewAnimation_.durationSeconds > 0.0001f
                         ? viewAnimation_.elapsedSeconds /
                               viewAnimation_.durationSeconds
                         : 1.0f;
  const float t = smoothStep(rawT);
  camera_->setPosition(glm::mix(viewAnimation_.startPosition,
                                viewAnimation_.targetPosition, t));
  camera_->setYawPitch(
      lerpAngleDegrees(viewAnimation_.startYawDegrees,
                       viewAnimation_.targetYawDegrees, t),
      viewAnimation_.startPitchDegrees +
          (viewAnimation_.targetPitchDegrees - viewAnimation_.startPitchDegrees) *
              t);
  if (rawT >= 1.0f) {
    camera_->setPosition(viewAnimation_.targetPosition);
    camera_->setYawPitch(viewAnimation_.targetYawDegrees,
                         viewAnimation_.targetPitchDegrees);
    viewAnimation_.active = false;
  }
}

void CameraController::updateCameraBuffer(
    container::gpu::CameraData &outCameraData,
    const container::gpu::AllocatedBuffer &cameraBuffer) const {
  if (!camera_)
    return;
  const float aspect = viewportAspectRatio(swapChainManager_.extent());

  outCameraData.viewProj = camera_->viewProjection(aspect);
  outCameraData.inverseViewProj = glm::inverse(outCameraData.viewProj);
  outCameraData.cameraWorldPosition = glm::vec4(camera_->position(), 1.0f);
  outCameraData.cameraForward = glm::vec4(camera_->frontVector(), 0.0f);

  float nearPlane = kDefaultNearPlane;
  float farPlane = kDefaultFarPlane;
  if (const auto *perspective =
          dynamic_cast<const container::scene::PerspectiveCamera *>(
              camera_.get())) {
    nearPlane = perspective->nearPlane();
    farPlane = perspective->farPlane();
  } else if (const auto *orthographic =
                 dynamic_cast<const container::scene::OrthographicCamera *>(
                     camera_.get())) {
    nearPlane = orthographic->nearPlane();
    farPlane = orthographic->farPlane();
  }
  (void)world_.setActiveCamera(outCameraData, nearPlane, farPlane);

  if (cameraBuffer.buffer != VK_NULL_HANDLE) {
    SceneController::writeToBuffer(allocationManager_, cameraBuffer,
                                   &outCameraData,
                                   sizeof(container::gpu::CameraData));
  }
}

container::ui::TransformControls
CameraController::cameraTransformControls() const {
  container::ui::TransformControls controls{};
  if (!camera_)
    return controls;
  controls.position = camera_->position();
  controls.rotationDegrees = {camera_->pitchDegrees(), camera_->yawDegrees(),
                              0.0f};
  controls.scale = camera_->scale();
  return controls;
}

container::ui::TransformControls
CameraController::nodeTransformControls(uint32_t nodeIndex) const {
  if (sceneGraph_.isNodeRetired(nodeIndex)) return {};
  if (const auto *node = sceneGraph_.getNode(nodeIndex)) {
    return decomposeTransform(node->localTransform);
  }
  return {};
}

void CameraController::applyCameraTransform(
    const container::ui::TransformControls &controls,
    container::gpu::CameraData &outCameraData,
    const container::gpu::AllocatedBuffer &cameraBuffer) {
  if (!camera_)
    return;
  cancelViewAnimation();
  camera_->setPosition(controls.position);
  camera_->setYawPitch(controls.rotationDegrees.y, controls.rotationDegrees.x);
  camera_->setScale(controls.scale);
  updateCameraBuffer(outCameraData, cameraBuffer);
}

std::optional<glm::mat4> CameraController::previewNodeTransform(
    uint32_t nodeIndex, const container::ui::TransformControls &controls,
    const glm::mat4* gestureStart) const {
  const auto *node = sceneGraph_.getNode(nodeIndex);
  if (node == nullptr || node->retired)
    return std::nullopt;
  auto transform = gestureStart ? *gestureStart : node->localTransform;
  const auto previous = decomposeTransform(transform);
  if (controls.rotationDegrees == previous.rotationDegrees &&
      controls.scale == previous.scale) {
    // Physics proxies can cancel a rotated, nonuniformly scaled parent using
    // a local basis that is not TRS. Moving must retain that compensation.
    transform[3] = glm::vec4{controls.position, transform[3].w};
  } else {
    transform = composeTransform(controls);
  }
  return transform;
}

bool CameraController::applyNodeTransform(
    uint32_t nodeIndex, uint32_t rootNode,
    const container::ui::TransformControls &controls,
    const std::function<void(const glm::mat4 &)> &beforeApply) {
  const auto transform = previewNodeTransform(nodeIndex, controls);
  if (!transform || *transform == sceneGraph_.getNode(nodeIndex)->localTransform)
    return false;
  if (beforeApply)
    beforeApply(*transform);
  sceneGraph_.setLocalTransform(nodeIndex, *transform);
  sceneGraph_.updateWorldTransforms();
  // Caller is responsible for triggering updateLightingData when rootNode
  // changes.
  (void)rootNode;
  return true;
}

void CameraController::selectMeshNode(uint32_t nodeIndex,
                                      uint32_t &selectedMeshNode) const {
  selectedMeshNode = sceneGraph_.getNode(nodeIndex) != nullptr &&
                         !sceneGraph_.isNodeRetired(nodeIndex)
                         ? nodeIndex
                         : container::scene::SceneGraph::kInvalidNode;
}

} // namespace container::renderer
