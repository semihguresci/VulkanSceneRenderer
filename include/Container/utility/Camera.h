#pragma once

#include <algorithm>
#include <optional>

#include "Container/common/CommonMath.h"

namespace container::scene {

class BaseCamera {
 public:
  virtual ~BaseCamera() = default;

  void setPosition(const glm::vec3& position) { position_ = position; }
  [[nodiscard]] const glm::vec3& position() const noexcept { return position_; }
  void setScale(const glm::vec3& scale) {
    scale_ = glm::max(scale, glm::vec3(0.001f));
  }
  [[nodiscard]] const glm::vec3& scale() const noexcept { return scale_; }

  void setYawPitch(float yawDegrees, float pitchDegrees) {
    orientationBasis_.reset();
    yawDegrees_ = yawDegrees;
    pitchDegrees_ = clampPitch(pitchDegrees);
  }
  [[nodiscard]] bool setOrientationBasis(const glm::vec3& direction,
                                        const glm::vec3& up) {
    const glm::dvec3 forward(direction);
    const glm::dvec3 vertical(up);
    const double forwardLength = glm::length(forward);
    const double upLength = glm::length(vertical);
    if (!std::isfinite(forwardLength) || !std::isfinite(upLength) ||
        forwardLength == 0.0 || upLength == 0.0) {
      return false;
    }
    const glm::dvec3 front = forward / forwardLength;
    const glm::dvec3 right = glm::cross(front, vertical / upLength);
    const double rightLength = glm::length(right);
    if (rightLength <= 1.0e-8) return false;
    const glm::dvec3 correctedUp = glm::cross(right / rightLength, front);
    orientationBasis_ = OrientationBasis{glm::vec3(front), glm::vec3(correctedUp)};

    const double horizontal = std::hypot(front.x, front.z);
    const glm::dvec3 heading = horizontal > 1.0e-8
        ? front : -std::copysign(1.0, front.y) * correctedUp;
    yawDegrees_ = static_cast<float>(glm::degrees(std::atan2(-heading.z, heading.x)));
    pitchDegrees_ = static_cast<float>(glm::degrees(std::atan2(front.y, horizontal)));
    return true;
  }
  [[nodiscard]] bool hasOrientationBasis() const noexcept {
    return orientationBasis_.has_value();
  }
  [[nodiscard]] float yawDegrees() const noexcept { return yawDegrees_; }
  [[nodiscard]] float pitchDegrees() const noexcept { return pitchDegrees_; }

  void addYawPitch(float yawOffset, float pitchOffset) {
    if (!orientationBasis_) {
      setYawPitch(yawDegrees_ + yawOffset, pitchDegrees_ + pitchOffset);
      return;
    }
    // Let a restored polar view tilt back into the usual navigation range.
    // Rotate both vectors to keep the restored roll.
    const float pitch = std::clamp(pitchDegrees_ + pitchOffset,
                                  std::min(pitchDegrees_, -89.0f),
                                  std::max(pitchDegrees_, 89.0f));
    const float yaw = glm::radians(yawDegrees_);
    const glm::vec3 pitchAxis{std::sin(yaw), 0.0f, std::cos(yaw)};
    const auto turn = glm::rotate(glm::mat4(1.0f), glm::radians(yawOffset), worldUp_) *
        glm::rotate(glm::mat4(1.0f), glm::radians(pitch - pitchDegrees_), pitchAxis);
    (void)setOrientationBasis(glm::mat3(turn) * orientationBasis_->direction,
                              glm::mat3(turn) * orientationBasis_->up);
  }

  void move(const glm::vec3& direction, float distance) {
    position_ += direction * distance;
  }

  [[nodiscard]] glm::vec3 frontVector() const {
    if (orientationBasis_) return orientationBasis_->direction;
    glm::vec3 front{};
    front.x = std::cos(glm::radians(yawDegrees_)) *
              std::cos(glm::radians(pitchDegrees_));
    front.y = std::sin(glm::radians(pitchDegrees_));
    // RH: camera looks down -Z, so Z component is negated.
    front.z = -std::sin(glm::radians(yawDegrees_)) *
              std::cos(glm::radians(pitchDegrees_));
    return glm::normalize(front);
  }

  [[nodiscard]] glm::vec3 upVector(const glm::vec3& front) const {
    if (orientationBasis_) return orientationBasis_->up;
    const glm::vec3 right = glm::normalize(glm::cross(front, worldUp_));
    return glm::normalize(glm::cross(right, front));
  }

  [[nodiscard]] glm::vec3 rightVector(const glm::vec3& front,
                                      const glm::vec3& up) const {
    return glm::normalize(glm::cross(front, up));
  }

  [[nodiscard]] glm::mat4 viewMatrix() const {
    const glm::vec3 front = frontVector();
    const glm::vec3 up = upVector(front);
    if (orientationBasis_) {
      const glm::vec3 right = rightVector(front, up);
      // Form the view directly so position + direction cannot lose direction
      // components when the camera is far from the origin.
      return {{right.x, up.x, -front.x, 0.0f},
              {right.y, up.y, -front.y, 0.0f},
              {right.z, up.z, -front.z, 0.0f},
              {-glm::dot(right, position_), -glm::dot(up, position_),
               glm::dot(front, position_), 1.0f}};
    }
    return container::math::lookAt(position_, position_ + front, up);
  }

  [[nodiscard]] glm::mat4 viewProjection(float aspectRatio) const {
    return projectionMatrix(aspectRatio) * viewMatrix();
  }

  virtual glm::mat4 projectionMatrix(float aspectRatio) const = 0;
  virtual glm::mat4 shadowProjectionMatrix(float aspectRatio) const {
    return projectionMatrix(aspectRatio);
  }
  void setFixedAspectRatio(std::optional<float> aspect) { fixedAspectRatio_ = aspect; }
  [[nodiscard]] std::optional<float> fixedAspectRatio() const noexcept {
    return fixedAspectRatio_;
  }

 protected:
  [[nodiscard]] float projectionAspectRatio(float viewportAspect) const noexcept {
    return fixedAspectRatio_.value_or(viewportAspect);
  }
  glm::vec3 position_{0.0f, 0.0f, 0.0f};
  glm::vec3 scale_{1.0f, 1.0f, 1.0f};
  glm::vec3 worldUp_{0.0f, 1.0f, 0.0f};
  float yawDegrees_{-135.0f};
  float pitchDegrees_{-35.0f};

 private:
  struct OrientationBasis { glm::vec3 direction, up; };
  std::optional<OrientationBasis> orientationBasis_;
  std::optional<float> fixedAspectRatio_;

  static float clampPitch(float pitchDegrees) {
    return std::clamp(pitchDegrees, -89.0f, 89.0f);
  }
};

class PerspectiveCamera : public BaseCamera {
 public:
  glm::mat4 projectionMatrix(float aspectRatio) const override {
    glm::mat4 projection = shadowProjectionMatrix(aspectRatio);
    if (infiniteFar_) {
      projection[2][2] = 0.0f;
      projection[3][2] = nearPlane_;
    }
    return projection;
  }
  glm::mat4 shadowProjectionMatrix(float aspectRatio) const override {
    return container::math::perspectiveRH_ReverseZ(
        glm::radians(fieldOfViewDegrees_), projectionAspectRatio(aspectRatio),
        nearPlane_, farPlane_);
  }

  [[nodiscard]] float fieldOfViewDegrees() const noexcept { return fieldOfViewDegrees_; }
  void setFieldOfView(float fovDegrees) { fieldOfViewDegrees_ = fovDegrees; }
  [[nodiscard]] float nearPlane() const noexcept { return nearPlane_; }
  [[nodiscard]] float farPlane() const noexcept { return farPlane_; }
  [[nodiscard]] bool infiniteFar() const noexcept { return infiniteFar_; }
  // Keep the finite far distance available to culling and shadows.
  void setNearFar(float nearPlane, float farPlane, bool infiniteFar = false) {
    nearPlane_ = nearPlane;
    farPlane_ = farPlane;
    infiniteFar_ = infiniteFar;
  }

 private:
  float fieldOfViewDegrees_{60.0f};
  float nearPlane_{0.1f};
  float farPlane_{100.0f};
  bool infiniteFar_{false};
};

class OrthographicCamera : public BaseCamera {
 public:
  glm::mat4 projectionMatrix(float aspectRatio) const override {
    const float halfHeight = 0.5f * viewHeight_;
    const float halfWidth = halfHeight * projectionAspectRatio(aspectRatio);
    return container::math::orthoRH_ReverseZ(-halfWidth, halfWidth, -halfHeight,
                                          halfHeight, nearPlane_, farPlane_);
  }

  void setViewHeight(float height) {
    viewHeight_ = std::max(height, 0.001f);
  }
  void setViewpointHeight(float height) { viewHeight_ = height; }
  [[nodiscard]] float viewHeight() const noexcept { return viewHeight_; }
  void setNearFar(float nearPlane, float farPlane) {
    nearPlane_ = nearPlane;
    farPlane_ = farPlane;
  }
  [[nodiscard]] float nearPlane() const noexcept { return nearPlane_; }
  [[nodiscard]] float farPlane() const noexcept { return farPlane_; }

 private:
  float viewHeight_{10.0f};
  float nearPlane_{0.1f};
  float farPlane_{100.0f};
};

}  // namespace container::scene
