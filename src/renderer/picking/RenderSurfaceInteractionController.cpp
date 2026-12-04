#include "Container/renderer/picking/RenderSurfaceInteractionController.h"

#include "Container/common/CommonGLFW.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/renderer/debug/DebugRenderState.h"
#include "Container/utility/InputManager.h"

#include <algorithm>
#include <array>

namespace container::renderer {

namespace {

bool anyControlKeyDown(const container::window::InputFrameSnapshot& input) {
  return input.keyDown(GLFW_KEY_LEFT_CONTROL) ||
         input.keyDown(GLFW_KEY_RIGHT_CONTROL);
}

bool anyShiftKeyDown(const container::window::InputFrameSnapshot& input) {
  return input.keyDown(GLFW_KEY_LEFT_SHIFT) ||
         input.keyDown(GLFW_KEY_RIGHT_SHIFT);
}

bool anyAltKeyDown(const container::window::InputFrameSnapshot& input) {
  return input.keyDown(GLFW_KEY_LEFT_ALT) || input.keyDown(GLFW_KEY_RIGHT_ALT);
}

bool hasCommandModifier(const container::window::InputFrameSnapshot& input) {
  constexpr std::array keys{GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL, GLFW_KEY_LEFT_ALT,
                            GLFW_KEY_RIGHT_ALT, GLFW_KEY_LEFT_SUPER, GLFW_KEY_RIGHT_SUPER};
  return std::ranges::any_of(keys, [&](int key) {
    // A complete chord can arrive during one poll, including the release.
    return input.keyDown(key) || input.keyReleased(key);
  });
}

bool anyPointerButtonDown(const container::window::InputFrameSnapshot& input) {
  return input.mouseButtonDown(GLFW_MOUSE_BUTTON_LEFT) ||
         input.mouseButtonDown(GLFW_MOUSE_BUTTON_MIDDLE) ||
         input.mouseButtonDown(GLFW_MOUSE_BUTTON_RIGHT);
}

bool escapePressed(const container::window::InputFrameSnapshot& input) {
  return input.keyPressed(GLFW_KEY_ESCAPE);
}

bool isTransformTool(container::ui::ViewportTool tool) {
  return tool == container::ui::ViewportTool::Translate ||
         tool == container::ui::ViewportTool::Rotate ||
         tool == container::ui::ViewportTool::Scale;
}

float wheelSpeedScale(const container::window::InputFrameSnapshot& input) {
  if (anyControlKeyDown(input)) {
    return 0.25f;
  }
  if (anyShiftKeyDown(input)) {
    return 3.0f;
  }
  return 1.0f;
}

float transformDragSpeedScale(
    const container::window::InputFrameSnapshot& input) {
  if (anyControlKeyDown(input)) {
    return 0.25f;
  }
  if (anyShiftKeyDown(input)) {
    return 3.0f;
  }
  return 1.0f;
}

const char* transformAxisLabel(container::ui::TransformAxis axis) {
  switch (axis) {
  case container::ui::TransformAxis::Free:
    return "Free";
  case container::ui::TransformAxis::X:
    return "X";
  case container::ui::TransformAxis::Y:
    return "Y";
  case container::ui::TransformAxis::Z:
    return "Z";
  }
  return "Free";
}

}  // namespace

void RenderSurfaceInteractionController::setTool(
    container::ui::ViewportTool tool) {
  if (state_.gesture == container::ui::ViewportGesture::TransformDrag &&
      (state_.tool != tool || state_.transformAxis != container::ui::TransformAxis::Free))
    transformConfigurationChanged_ = true;
  state_.tool = tool;
  state_.transformAxis = container::ui::TransformAxis::Free;
  state_.hoverTransformAxis = container::ui::TransformAxis::Free;
}

void RenderSurfaceInteractionController::setTransformSpace(
    container::ui::TransformSpace transformSpace) {
  if (state_.gesture == container::ui::ViewportGesture::TransformDrag && state_.transformSpace != transformSpace)
    transformConfigurationChanged_ = true;
  state_.transformSpace = transformSpace;
}

void RenderSurfaceInteractionController::setTransformAxis(
    container::ui::TransformAxis transformAxis) {
  if (state_.gesture == container::ui::ViewportGesture::TransformDrag && state_.transformAxis != transformAxis)
    transformConfigurationChanged_ = true;
  state_.transformAxis = transformAxis;
}

void RenderSurfaceInteractionController::setNavigationStyle(
    container::ui::ViewportNavigationStyle style) {
  state_.navigationStyle = style;
}

void RenderSurfaceInteractionController::setTransformSnapEnabled(
    bool enabled) {
  if (state_.gesture == container::ui::ViewportGesture::TransformDrag && state_.transformSnapEnabled != enabled)
    transformConfigurationChanged_ = true;
  state_.transformSnapEnabled = enabled;
}

void RenderSurfaceInteractionController::setGesture(
    container::ui::ViewportGesture gesture) {
  state_.gesture = gesture;
  if (gesture != container::ui::ViewportGesture::None) {
    state_.hoverTransformAxis = container::ui::TransformAxis::Free;
  }
}

void RenderSurfaceInteractionController::beginTransformGesture(
    container::ui::ViewportTool tool, container::ui::TransformSpace space,
    container::ui::TransformAxis axis, bool snapEnabled,
    const TransformGestureCallbacks& callbacks, int pointerButton,
    uint64_t leftButtonPressId) {
  if (state_.gesture != container::ui::ViewportGesture::None) return;
  if (callbacks.begin) callbacks.begin(tool, space, axis, snapEnabled);
  state_.tool = tool;
  state_.transformSpace = space;
  state_.transformAxis = axis;
  state_.transformSnapEnabled = snapEnabled;
  setGesture(container::ui::ViewportGesture::TransformDrag);
  activePointerButton_ = pointerButton;
  transformConfigurationChanged_ = false;
  transformEnding_ = false;
  activeLeftButtonPressId_ = leftButtonPressId;
  if (leftButtonPressId) lastTransformPressId_ = leftButtonPressId;
}

void RenderSurfaceInteractionController::processTransformGestureLifecycle(
    const container::window::InputFrameSnapshot& input,
    const TransformGestureCallbacks& callbacks, bool hasSelection,
    const TransformGestureUpdate& update) {
  if (state_.gesture != container::ui::ViewportGesture::TransformDrag) return;
  std::optional<TransformGestureCancelReason> cancel;
  if (!input.focused) cancel = TransformGestureCancelReason::FocusLost;
  else if (escapePressed(input)) cancel = TransformGestureCancelReason::Escape;
  else if (!hasSelection) cancel = TransformGestureCancelReason::SelectionLost;
  if (cancel) {
    if (callbacks.cancel) callbacks.cancel(*cancel);
  } else {
    bool released = activePointerButton_ >= 0 &&
        (input.mouseButtonReleased(activePointerButton_) || !input.mouseButtonDown(activePointerButton_));
    double deltaX = input.cursorDeltaX;
    double deltaY = input.cursorDeltaY;
    if (activePointerButton_ == GLFW_MOUSE_BUTTON_LEFT) {
      if (!activeLeftButtonPressId_) activeLeftButtonPressId_ = input.leftButtonPressId;
      const auto motion = std::ranges::find(input.leftButtonMotions, activeLeftButtonPressId_,
                                            &container::window::LeftButtonMotion::pressId);
      const bool hasMotion = motion != input.leftButtonMotions.end();
      deltaX = hasMotion ? motion->deltaX : 0.0;
      deltaY = hasMotion ? motion->deltaY : 0.0;
      released = (hasMotion && motion->released) || input.leftButtonPressId != activeLeftButtonPressId_ ||
                 !input.mouseButtonDown(GLFW_MOUSE_BUTTON_LEFT);
    }
    if (!transformEnding_ && !transformConfigurationChanged_ && update && (deltaX != 0.0 || deltaY != 0.0)) {
      const auto scale = static_cast<double>(transformDragSpeedScale(input));
      update(state_.tool, state_.transformSpace, state_.transformAxis,
             state_.transformSnapEnabled, deltaX * scale, deltaY * scale);
    }
    if (!transformEnding_ && !released && !transformConfigurationChanged_) return;
    // A failed End keeps ownership for retry without publishing the final motion twice.
    transformEnding_ = true;
    if (callbacks.end) callbacks.end();
  }
  setGesture(container::ui::ViewportGesture::None);
  activePointerButton_ = -1;
  transformConfigurationChanged_ = false;
  transformEnding_ = false;
  activeLeftButtonPressId_ = 0;
}

void RenderSurfaceInteractionController::process(Context context) {
  const auto input = context.inputManager.frameSnapshot();

  const bool cancelPressed = escapePressed(input);
  const bool hadActiveGesture =
      state_.gesture != container::ui::ViewportGesture::None;
  if (state_.gesture == container::ui::ViewportGesture::MeasurementRegion &&
      (!input.focused || cancelPressed || state_.tool != container::ui::ViewportTool::Measure ||
       !context.measurementRegion.begin)) {
    if (context.measurementRegion.cancel) context.measurementRegion.cancel();
    stopMeasurementRegionGesture();
  }
  processTransformGestureLifecycle(input, context.transformGestureCallbacks,
                                   context.hasSelection, context.transformSelectedByDrag);
  if (!input.focused) {
    context.inputManager.setLookMode(false);
    setGesture(container::ui::ViewportGesture::None);
    activePointerButton_ = -1;
  } else if (cancelPressed &&
             (hadActiveGesture || !context.guiCapturingKeyboard)) {
    context.inputManager.setLookMode(false);
    setGesture(container::ui::ViewportGesture::None);
    activePointerButton_ = -1;
    if (hadActiveGesture) {
      if (context.setStatusMessage) {
        context.setStatusMessage("Viewport gesture cancelled");
      }
    } else if (state_.tool != container::ui::ViewportTool::Select) {
      if (state_.tool == container::ui::ViewportTool::Measure && context.cancelMeasurement)
        context.cancelMeasurement();
      setTool(container::ui::ViewportTool::Select);
      if (context.setStatusMessage) {
        context.setStatusMessage("Viewport tool: Select");
      }
    } else if (context.clearSelection && context.hasSelection) {
      context.clearSelection();
    }
  }

  const bool viewportOwnsGesture =
      state_.gesture != container::ui::ViewportGesture::None;
  const bool shortcutsAllowed =
      viewportOwnsGesture || !context.guiCapturingKeyboard;
  handleDebugShortcuts(input, context, shortcutsAllowed);
  handleToolShortcuts(input, context, shortcutsAllowed);

  const bool canBeginRegion = input.focused && !cancelPressed &&
      !context.guiCapturingMouse && !anyAltKeyDown(input) &&
      !input.mouseButtonDown(GLFW_MOUSE_BUTTON_MIDDLE) && !input.mouseButtonDown(GLFW_MOUSE_BUTTON_RIGHT);
  if (processMeasurementRegionGesture(input, context, canBeginRegion)) {
    if (context.clearHover) context.clearHover();
    context.inputManager.endFrame();
    return;
  }

  handleLookOwnership(input, context);

  const bool viewportInputAllowed =
      input.focused &&
      (state_.gesture != container::ui::ViewportGesture::None ||
       !context.guiCapturingMouse);
  handleViewportActions(input, context, viewportInputAllowed);

  if (state_.gesture == container::ui::ViewportGesture::FlyLook) {
    (void)context.inputManager.update(context.deltaTime);
  } else {
    context.inputManager.endFrame();
  }
}

void RenderSurfaceInteractionController::stopMeasurementRegionGesture() {
  if (state_.gesture != container::ui::ViewportGesture::MeasurementRegion) return;
  setGesture(container::ui::ViewportGesture::None);
  activeLeftButtonPressId_ = 0;
}

bool RenderSurfaceInteractionController::processMeasurementRegionGesture(
    const container::window::InputFrameSnapshot& input, Context& context, bool beginAllowed) {
  using container::ui::ViewportGesture;
  using container::ui::ViewportTool;
  if (!context.measurementRegion.begin || state_.tool != ViewportTool::Measure) return false;

  bool handled = state_.gesture == ViewportGesture::MeasurementRegion;
  for (const auto& motion : input.leftButtonMotions) {
    if (state_.gesture == ViewportGesture::None && beginAllowed && motion.pressed) {
      handled = true;
      if (!context.measurementRegion.begin(motion.pressX, motion.pressY)) continue;
      activeLeftButtonPressId_ = motion.pressId;
      setGesture(ViewportGesture::MeasurementRegion);
    }
    if (state_.gesture != ViewportGesture::MeasurementRegion || motion.pressId != activeLeftButtonPressId_)
      continue;
    if (context.measurementRegion.update) {
      for (const auto& sample : motion.cursorSamples)
        context.measurementRegion.update(sample[0], sample[1]);
    }
    if (motion.released) {
      if (context.measurementRegion.commit) context.measurementRegion.commit();
      stopMeasurementRegionGesture();
    }
  }
  if (state_.gesture == ViewportGesture::MeasurementRegion && !input.mouseButtonDown(GLFW_MOUSE_BUTTON_LEFT)) {
    if (context.measurementRegion.cancel) context.measurementRegion.cancel();
    stopMeasurementRegionGesture();
  }
  return handled;
}

void RenderSurfaceInteractionController::handleDebugShortcuts(
    const container::window::InputFrameSnapshot& input, Context& context,
    bool shortcutsAllowed) {
  if (!shortcutsAllowed) {
    return;
  }

  if (input.keyPressed(GLFW_KEY_F6)) {
    context.debugState.directionalOnly = !context.debugState.directionalOnly;
    if (context.setStatusMessage) {
      context.setStatusMessage(
          context.debugState.directionalOnly
              ? "Debug: directional-only enabled"
              : "Debug: directional-only disabled");
    }
  }

  if (input.keyPressed(GLFW_KEY_F7)) {
    context.debugState.visualizePointLightStencil =
        !context.debugState.visualizePointLightStencil;
    if (context.setStatusMessage) {
      context.setStatusMessage(
          context.debugState.visualizePointLightStencil
              ? "Debug: point-light stencil visualization enabled"
              : "Debug: point-light stencil visualization disabled");
    }
  }

  if (input.keyPressed(GLFW_KEY_F8)) {
    context.debugState.freezeCulling = !context.debugState.freezeCulling;
    if (!context.debugState.freezeCulling && context.onCullingUnfrozen) {
      context.onCullingUnfrozen();
    }
    if (context.setStatusMessage) {
      context.setStatusMessage(
          context.debugState.freezeCulling
              ? "Debug: culling camera frozen (F8 to unfreeze)"
              : "Debug: culling camera unfrozen");
    }
  }
}

void RenderSurfaceInteractionController::handleToolShortcuts(
    const container::window::InputFrameSnapshot& input, Context& context,
    bool shortcutsAllowed) {
  if (!shortcutsAllowed ||
      state_.gesture != container::ui::ViewportGesture::None ||
      input.mouseButtonDown(GLFW_MOUSE_BUTTON_RIGHT) ||
      hasCommandModifier(input)) {
    return;
  }

  auto setToolWithStatus = [&](container::ui::ViewportTool tool,
                               const char* label) {
    setTool(tool);
    if (context.setStatusMessage) {
      context.setStatusMessage(std::string("Viewport tool: ") + label);
    }
  };

  if (input.keyPressed(GLFW_KEY_M)) {
    if (state_.tool == container::ui::ViewportTool::Measure)
      setToolWithStatus(container::ui::ViewportTool::Select, "Select");
    else
      setToolWithStatus(container::ui::ViewportTool::Measure, "Measure");
    return;
  }
  if (state_.tool == container::ui::ViewportTool::Measure) {
    if (input.keyPressed(GLFW_KEY_ENTER) || input.keyPressed(GLFW_KEY_KP_ENTER)) {
      if (context.finishMeasurement && context.finishMeasurement())
        setTool(container::ui::ViewportTool::Select);
      return;
    }
    if (input.keyPressed(GLFW_KEY_BACKSPACE)) {
      if (context.undoMeasurementPoint)
        context.undoMeasurementPoint();
      return;
    }
  }

  if (input.keyPressed(GLFW_KEY_W)) {
    setToolWithStatus(container::ui::ViewportTool::Translate, "Move");
  } else if (input.keyPressed(GLFW_KEY_E)) {
    setToolWithStatus(container::ui::ViewportTool::Rotate, "Rotate");
  } else if (input.keyPressed(GLFW_KEY_R)) {
    setToolWithStatus(container::ui::ViewportTool::Scale, "Scale");
  }

  if (state_.tool != container::ui::ViewportTool::Measure && input.keyPressed(GLFW_KEY_L)) {
    setTransformSpace(state_.transformSpace ==
                              container::ui::TransformSpace::Local
                          ? container::ui::TransformSpace::World
                          : container::ui::TransformSpace::Local);
    if (context.setStatusMessage) {
      context.setStatusMessage(
          state_.transformSpace == container::ui::TransformSpace::Local
              ? "Transform space: Local"
              : "Transform space: World");
    }
  }

  auto toggleAxisWithStatus = [&](container::ui::TransformAxis axis,
                                  const char* label) {
    const container::ui::TransformAxis nextAxis =
        state_.transformAxis == axis ? container::ui::TransformAxis::Free
                                     : axis;
    setTransformAxis(nextAxis);
    if (context.setStatusMessage) {
      context.setStatusMessage(
          std::string("Transform axis: ") +
          (nextAxis == container::ui::TransformAxis::Free ? "Free" : label));
    }
  };

  if (isTransformTool(state_.tool)) {
    if (input.keyPressed(GLFW_KEY_X)) {
      toggleAxisWithStatus(container::ui::TransformAxis::X, "X");
    } else if (input.keyPressed(GLFW_KEY_Y)) {
      toggleAxisWithStatus(container::ui::TransformAxis::Y, "Y");
    } else if (input.keyPressed(GLFW_KEY_Z)) {
      toggleAxisWithStatus(container::ui::TransformAxis::Z, "Z");
    }
    if (input.keyPressed(GLFW_KEY_S)) {
      setTransformSnapEnabled(!state_.transformSnapEnabled);
      if (context.setStatusMessage) {
        context.setStatusMessage(state_.transformSnapEnabled
                                     ? "Transform snapping enabled"
                                     : "Transform snapping disabled");
      }
    }
  }
}

void RenderSurfaceInteractionController::handleLookOwnership(
    const container::window::InputFrameSnapshot& input, Context& context) {
  if (state_.gesture == container::ui::ViewportGesture::TransformDrag) return;
  if (state_.gesture != container::ui::ViewportGesture::None) {
    const bool gestureButtonReleased =
        activePointerButton_ >= 0 &&
        input.mouseButtonReleased(activePointerButton_);
    const bool gestureButtonStillDown =
        activePointerButton_ < 0 || input.mouseButtonDown(activePointerButton_);
    if (gestureButtonReleased || !gestureButtonStillDown || !input.focused) {
      context.inputManager.setLookMode(false);
      setGesture(container::ui::ViewportGesture::None);
      activePointerButton_ = -1;
    }
    return;
  }

  if (context.guiCapturingMouse) {
    return;
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_MIDDLE)) {
    const bool shiftDown = anyShiftKeyDown(input);
    const bool revitStyle =
        state_.navigationStyle == container::ui::ViewportNavigationStyle::Revit;
    setGesture(revitStyle
                   ? (shiftDown ? container::ui::ViewportGesture::Orbit
                                : container::ui::ViewportGesture::Pan)
                   : (shiftDown ? container::ui::ViewportGesture::Pan
                                : container::ui::ViewportGesture::Orbit));
    activePointerButton_ = GLFW_MOUSE_BUTTON_MIDDLE;
    return;
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_LEFT) && anyAltKeyDown(input)) {
    setGesture(container::ui::ViewportGesture::Orbit);
    activePointerButton_ = GLFW_MOUSE_BUTTON_LEFT;
    return;
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_LEFT) &&
      isTransformTool(state_.tool) &&
      context.hasSelection &&
      context.transformSelectedByDrag &&
      context.pickTransformGizmoAxisAtCursor) {
    for (const auto& motion : input.leftButtonMotions) {
      if (!motion.pressed || motion.pressId <= lastTransformPressId_) continue;
      const auto pickedAxis = context.pickTransformGizmoAxisAtCursor(motion.pressX, motion.pressY);
      if (!pickedAxis) continue;
      beginTransformGesture(state_.tool, state_.transformSpace, *pickedAxis,
          state_.transformSnapEnabled, context.transformGestureCallbacks,
          GLFW_MOUSE_BUTTON_LEFT, motion.pressId);
      if (context.setStatusMessage) {
        context.setStatusMessage(std::string("Transform axis: ") +
                                 transformAxisLabel(*pickedAxis));
      }
      processTransformGestureLifecycle(input, context.transformGestureCallbacks,
                                       context.hasSelection, context.transformSelectedByDrag);
      if (state_.gesture == container::ui::ViewportGesture::TransformDrag) return;
    }
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_RIGHT) && anyAltKeyDown(input)) {
    setGesture(container::ui::ViewportGesture::Pan);
    activePointerButton_ = GLFW_MOUSE_BUTTON_RIGHT;
    return;
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_RIGHT) &&
      anyShiftKeyDown(input)) {
    setGesture(container::ui::ViewportGesture::Pan);
    activePointerButton_ = GLFW_MOUSE_BUTTON_RIGHT;
    return;
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_RIGHT)) {
    if (context.cameraController.isOrthographic()) {
      setGesture(container::ui::ViewportGesture::Pan);
      activePointerButton_ = GLFW_MOUSE_BUTTON_RIGHT;
      return;
    }
    context.inputManager.setLookMode(true);
    setGesture(container::ui::ViewportGesture::FlyLook);
    activePointerButton_ = GLFW_MOUSE_BUTTON_RIGHT;
  }
}

void RenderSurfaceInteractionController::handleViewportActions(
    const container::window::InputFrameSnapshot& input, Context& context,
    bool viewportInputAllowed) {
  const bool keyboardAllowed = input.focused && !context.guiCapturingKeyboard;
  if (keyboardAllowed && state_.gesture == container::ui::ViewportGesture::None) {
    const bool panLeft = input.keyDown(GLFW_KEY_LEFT);
    const bool panRight = input.keyDown(GLFW_KEY_RIGHT);
    const bool panUp = input.keyDown(GLFW_KEY_UP);
    const bool panDown = input.keyDown(GLFW_KEY_DOWN);
    if (panLeft || panRight || panUp || panDown) {
      const float baseStep = anyShiftKeyDown(input) ? 24.0f
                         : anyControlKeyDown(input) ? 4.0f
                                                    : 12.0f;
      const float deltaX =
          (panRight ? baseStep : 0.0f) - (panLeft ? baseStep : 0.0f);
      const float deltaY =
          (panUp ? baseStep : 0.0f) - (panDown ? baseStep : 0.0f);
      context.cameraController.moveInViewPlane(context.selectedMeshNode, deltaX,
                                               deltaY, 1.0f);
    }
  }
  const bool resetView = input.keyPressed(GLFW_KEY_HOME);
  const bool frameSelection = input.keyPressed(GLFW_KEY_F);
  if (keyboardAllowed && (resetView || frameSelection) && !hasCommandModifier(input) &&
      (!context.beginViewportNavigation || context.beginViewportNavigation())) {
    if (resetView) {
      context.cameraController.resetCameraForScene();
      if (context.setStatusMessage) {
        context.setStatusMessage("Camera reset to scene bounds");
      }
    } else {
      context.cameraController.frameNodeOrScene(context.selectedMeshNode);
      if (context.setStatusMessage) {
        context.setStatusMessage("Camera framed selection");
      }
    }
  }

  if (!viewportInputAllowed) {
    if (context.clearHover) {
      context.clearHover();
    }
    return;
  }

  if (state_.gesture == container::ui::ViewportGesture::Orbit &&
      (input.cursorDeltaX != 0.0 || input.cursorDeltaY != 0.0)) {
    context.cameraController.orbit(
        context.selectedMeshNode, static_cast<float>(input.cursorDeltaX),
        static_cast<float>(input.cursorDeltaY),
        anyShiftKeyDown(input) ? 0.25f : 1.0f);
  } else if (state_.gesture == container::ui::ViewportGesture::Pan &&
             (input.cursorDeltaX != 0.0 || input.cursorDeltaY != 0.0)) {
    context.cameraController.pan(
        context.selectedMeshNode, static_cast<float>(input.cursorDeltaX),
        static_cast<float>(input.cursorDeltaY),
        anyShiftKeyDown(input) ? 0.25f : 1.0f);
  }

  bool transformGizmoHovered = false;
  state_.hoverTransformAxis = container::ui::TransformAxis::Free;
  if (state_.gesture == container::ui::ViewportGesture::None &&
      !anyPointerButtonDown(input) &&
      isTransformTool(state_.tool) &&
      context.hasSelection &&
      context.pickTransformGizmoAxisAtCursor) {
    if (const auto pickedAxis = context.pickTransformGizmoAxisAtCursor(
            input.framebufferCursorX, input.framebufferCursorY)) {
      transformGizmoHovered = true;
      state_.hoverTransformAxis = *pickedAxis;
    }
  }

  if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_LEFT) &&
      state_.tool == container::ui::ViewportTool::Select &&
      !anyAltKeyDown(input) && context.selectAtCursor) {
    context.selectAtCursor(input.framebufferCursorX, input.framebufferCursorY);
  } else if (input.mouseButtonPressed(GLFW_MOUSE_BUTTON_LEFT) &&
             state_.tool == container::ui::ViewportTool::Measure &&
             state_.gesture == container::ui::ViewportGesture::None &&
             !context.measurementRegion.begin && !anyAltKeyDown(input) && context.selectAtCursor) {
    for (const auto& motion : input.leftButtonMotions) {
      if (motion.pressed)
        context.selectAtCursor(motion.pressX, motion.pressY);
    }
  }

  if (state_.gesture == container::ui::ViewportGesture::None &&
      !anyPointerButtonDown(input) && !transformGizmoHovered &&
      context.hoverAtCursor) {
    context.hoverAtCursor(input.framebufferCursorX, input.framebufferCursorY);
  } else if (transformGizmoHovered && context.clearHover) {
    context.clearHover();
  } else if (state_.gesture != container::ui::ViewportGesture::None &&
             context.clearHover) {
    context.clearHover();
  }

  if (input.scrollDeltaY == 0.0) {
    return;
  }

  if (state_.gesture == container::ui::ViewportGesture::FlyLook) {
    context.cameraController.adjustMoveSpeed(
        static_cast<float>(input.scrollDeltaY));
    if (context.setStatusMessage) {
      context.setStatusMessage(
          "Fly speed: " + std::to_string(context.cameraController.moveSpeed()));
    }
    return;
  }

  context.cameraController.dolly(context.selectedMeshNode,
                                 static_cast<float>(input.scrollDeltaY),
                                 wheelSpeedScale(input));
}

}  // namespace container::renderer
