#include <Container/ecs/World.h>
#include <Container/renderer/bim/MeasurementRegionBoxGizmo.h>
#include <Container/renderer/debug/DebugRenderState.h>
#include <Container/renderer/picking/RenderSurfaceInteractionController.h>
#include <Container/renderer/scene/CameraController.h>
#include <Container/utility/AllocationManager.h>
#include <Container/utility/InputManager.h>
#include <Container/utility/SceneGraph.h>
#include <Container/utility/SwapChainManager.h>
#include <Container/common/CommonGLFW.h>

#include <gtest/gtest.h>
#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using Controller=container::renderer::RenderSurfaceInteractionController;
using Reason=Controller::TransformGestureCancelReason;
using namespace container::ui;
using container::window::InputManager;

TEST(TransformGestureLifecycle, PhysicalPressAndReleaseHaveOneBoundaryEvenWithoutDeltas) {
  Controller controller;InputManager input;
  std::vector<int> events;
  Controller::TransformGestureCallbacks callbacks{
      [&](auto tool,auto space,auto axis,bool snap) {
        EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
        EXPECT_EQ(tool,ViewportTool::Translate);EXPECT_EQ(space,TransformSpace::Local);
        EXPECT_EQ(axis,TransformAxis::Y);EXPECT_TRUE(snap);events.push_back(1);
      },[&] {EXPECT_EQ(controller.state().gesture,ViewportGesture::TransformDrag);events.push_back(2);},
      [&](auto) {events.push_back(3);}};
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
  controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::Local,TransformAxis::Y,true,callbacks);
  controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::Local,TransformAxis::Y,true,callbacks);
  for(int i=0;i<4;++i) {controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks);input.endFrame();}
  EXPECT_EQ(events,(std::vector<int>{1}));
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
  controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks);
  controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks);
  EXPECT_EQ(events,(std::vector<int>{1,2}));EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
}

TEST(TransformGestureLifecycle, EscapeFocusLossAndSelectionLossCancelBeforeDiscardExactlyOnce) {
  for(const auto reason : {Reason::Escape,Reason::FocusLost,Reason::SelectionLost}) {
    SCOPED_TRACE(int(reason));Controller controller;InputManager input;int cancelled{},ended{},updated{};
    Controller::TransformGestureCallbacks callbacks{{},[&] {++ended;},[&](auto actual) {
      EXPECT_EQ(actual,reason);EXPECT_EQ(controller.state().gesture,ViewportGesture::TransformDrag);++cancelled;
    }};
    input.enqueueMouseDelta(0,0);
    input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
    controller.beginTransformGesture(ViewportTool::Rotate,TransformSpace::World,TransformAxis::Free,false,callbacks);
    input.endFrame();
    input.enqueueMouseDelta(2,3);
    input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
    if(reason==Reason::Escape) input.handleKey(GLFW_KEY_ESCAPE,GLFW_PRESS);
    if(reason==Reason::FocusLost) {input.handleKey(GLFW_KEY_ESCAPE,GLFW_PRESS);input.handleWindowFocus(false);}
    controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks,reason!=Reason::SelectionLost,
        [&](auto,auto,auto,bool,double,double) {++updated;});
    controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks,false);
    EXPECT_EQ(cancelled,1);EXPECT_EQ(ended,0);EXPECT_EQ(updated,0);
    EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
  }
}

TEST(TransformGestureLifecycle, ToolSpaceAxisAndSnapChangesFinishTheOldGestureWithoutCancellation) {
  for(int change=0;change<4;++change) {
    SCOPED_TRACE(change);Controller controller;InputManager input;int ended{},cancelled{},updated{};
    Controller::TransformGestureCallbacks callbacks{{},[&] {++ended;},[&](auto) {++cancelled;}};
    input.enqueueMouseDelta(0,0);
    input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
    controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::World,TransformAxis::X,false,callbacks);
    input.enqueueMouseDelta(2,3);
    if(change==0) controller.setTool(ViewportTool::Scale);
    if(change==1) controller.setTransformSpace(TransformSpace::Local);
    if(change==2) controller.setTransformAxis(TransformAxis::Z);
    if(change==3) controller.setTransformSnapEnabled(true);
    controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks,true,
        [&](auto,auto,auto,bool,double,double) {++updated;});
    controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks);
    EXPECT_EQ(ended,1);EXPECT_EQ(cancelled,0);EXPECT_EQ(updated,0);
    EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
  }
}

TEST(TransformGestureLifecycle, FailedCallbacksKeepOwnershipForPublicationRetry) {
  Controller controller;InputManager input;
  Controller::TransformGestureCallbacks callbacks;
  callbacks.begin=[](auto,auto,auto,bool) {throw std::runtime_error("Denied light Begin");};
  EXPECT_THROW(controller.beginTransformGesture(ViewportTool::Scale,TransformSpace::World,TransformAxis::X,false,callbacks),std::runtime_error);
  EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
  callbacks.begin={};input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
  controller.beginTransformGesture(ViewportTool::Scale,TransformSpace::World,TransformAxis::X,false,callbacks);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
  callbacks.end=[] {throw std::runtime_error("Denied light End");};
  EXPECT_THROW(controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks),std::runtime_error);
  EXPECT_EQ(controller.state().gesture,ViewportGesture::TransformDrag);
  input.handleKey(GLFW_KEY_ESCAPE,GLFW_PRESS);
  callbacks.cancel=[](auto) {throw std::runtime_error("Denied light Cancel");};
  EXPECT_THROW(controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks),std::runtime_error);
  EXPECT_EQ(controller.state().gesture,ViewportGesture::TransformDrag);
  int cancelled{};callbacks.cancel=[&](auto reason) {EXPECT_EQ(reason,Reason::Escape);++cancelled;};
  controller.processTransformGestureLifecycle(input.frameSnapshot(),callbacks);
  EXPECT_EQ(cancelled,1);EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
}

TEST(TransformGestureLifecycle, AppliesOnlyMotionFromEachPressAndDeliversReleaseDeltaBeforeEnd) {
  Controller controller;
  InputManager input;
  std::vector<std::array<double,2>> deltas;
  std::vector<size_t> updateCountsAtEnd;
  Controller::TransformGestureCallbacks callbacks{{},[&] {updateCountsAtEnd.push_back(deltas.size());},{}};
  const Controller::TransformGestureUpdate update = [&](auto tool,auto space,auto axis,bool snap,double x,double y) {
    EXPECT_EQ(tool,ViewportTool::Translate);
    EXPECT_EQ(space,TransformSpace::World);
    EXPECT_EQ(axis,TransformAxis::X);
    EXPECT_FALSE(snap);
    deltas.push_back({x,y});
  };

  input.enqueueMouseDelta(5,5);
  input.enqueueMouseDelta(30,20); // Hover motion before the press.
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
  input.enqueueMouseDelta(34,17);
  auto frame=input.frameSnapshot();
  ASSERT_EQ(frame.leftButtonMotions.size(),1u);
  EXPECT_EQ(frame.leftButtonMotions[0].pressX,30);
  EXPECT_EQ(frame.leftButtonMotions[0].pressY,20);
  controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::World,TransformAxis::X,false,callbacks,
      GLFW_MOUSE_BUTTON_LEFT,frame.leftButtonPressId);
  controller.processTransformGestureLifecycle(frame,callbacks,true,update);
  EXPECT_EQ(deltas,(std::vector<std::array<double,2>>{{4,3}}));
  EXPECT_TRUE(updateCountsAtEnd.empty());
  input.endFrame();

  input.enqueueMouseDelta(39,18);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
  input.enqueueMouseDelta(70,40); // Neither gesture owns this motion.
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
  input.enqueueMouseDelta(80,45);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
  input.enqueueMouseDelta(95,65); // Motion after both releases.
  frame=input.frameSnapshot();
  ASSERT_EQ(frame.leftButtonMotions.size(),2u);
  EXPECT_EQ(frame.leftButtonMotions[1].pressX,70);
  EXPECT_EQ(frame.leftButtonMotions[1].pressY,40);
  controller.processTransformGestureLifecycle(frame,callbacks,true,update);
  EXPECT_EQ(deltas,(std::vector<std::array<double,2>>{{4,3},{5,-1}}));
  EXPECT_EQ(updateCountsAtEnd,(std::vector<size_t>{2}));

  controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::World,TransformAxis::X,false,callbacks,
      GLFW_MOUSE_BUTTON_LEFT,frame.leftButtonPressId);
  controller.processTransformGestureLifecycle(frame,callbacks,true,update);
  EXPECT_EQ(deltas,(std::vector<std::array<double,2>>{{4,3},{5,-1},{10,-5}}));
  EXPECT_EQ(updateCountsAtEnd,(std::vector<size_t>{2,3}));
  EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
}

TEST(TransformGestureLifecycle, RetryingEndDoesNotApplyTheReleaseDeltaAgain) {
  Controller controller;
  InputManager input;
  int ended{};
  int updates{};
  Controller::TransformGestureCallbacks callbacks{{},[&] {
    EXPECT_EQ(updates,1);
    if (++ended==1) throw std::runtime_error("Denied End");
  },{}};
  const Controller::TransformGestureUpdate update = [&](auto,auto,auto,bool,double x,double y) {
    EXPECT_EQ(x,9);
    EXPECT_EQ(y,-7);
    ++updates;
  };
  input.enqueueMouseDelta(1,2);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
  controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::World,TransformAxis::X,false,callbacks);
  input.enqueueMouseDelta(10,9);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
  const auto frame=input.frameSnapshot();
  EXPECT_THROW(controller.processTransformGestureLifecycle(frame,callbacks,true,update),std::runtime_error);
  EXPECT_EQ(controller.state().gesture,ViewportGesture::TransformDrag);
  controller.processTransformGestureLifecycle(frame,callbacks,true,update);
  EXPECT_EQ(updates,1);
  EXPECT_EQ(ended,2);
  EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
}

TEST(TransformGestureLifecycle, DefaultCallbacksPreserveOrdinaryObjectGestureBehavior) {
  Controller controller;InputManager input;
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_PRESS);
  controller.beginTransformGesture(ViewportTool::Translate,TransformSpace::World,TransformAxis::X,false,{});
  controller.processTransformGestureLifecycle(input.frameSnapshot(),{});
  EXPECT_EQ(controller.state().gesture,ViewportGesture::TransformDrag);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT,GLFW_RELEASE);
  controller.processTransformGestureLifecycle(input.frameSnapshot(),{});
  EXPECT_EQ(controller.state().gesture,ViewportGesture::None);
}

class ViewportMeasurementInput : public testing::Test {
protected:
  container::gpu::AllocationManager allocation;
  container::gpu::SwapChainManager swapchain{nullptr, VK_NULL_HANDLE,
                                             VK_NULL_HANDLE, VK_NULL_HANDLE, {}};
  container::scene::SceneGraph graph;
  container::ecs::World world;
  InputManager input;
  container::renderer::CameraController camera{nullptr, allocation, swapchain,
      graph, nullptr, nullptr, world, input};
  container::renderer::DebugRenderState debug;
  Controller controller;
  Controller::Context context{input, camera, debug};
};

TEST_F(ViewportMeasurementInput, RoutesEveryQueuedPressAtItsOwnPosition) {
  controller.setTool(ViewportTool::Measure);
  std::vector<std::array<double, 2>> points;
  context.selectAtCursor = [&](double x, double y) { points.push_back({x, y}); };
  input.enqueueMouseDelta(17, 29);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
  input.enqueueMouseDelta(61, 35);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
  input.enqueueMouseDelta(64, 39);

  controller.process(context);
  controller.process(context);
  EXPECT_EQ(points, (std::vector<std::array<double, 2>>{{17, 29}, {61, 35}}));
}

TEST_F(ViewportMeasurementInput, BackspaceRespectsKeyboardCaptureAndActiveTool) {
  int undos = 0;
  context.undoMeasurementPoint = [&] { ++undos; };
  const auto backspace = [&] {
    input.handleKey(GLFW_KEY_BACKSPACE, GLFW_PRESS);
    input.handleKey(GLFW_KEY_BACKSPACE, GLFW_RELEASE);
    controller.process(context);
  };

  backspace();
  EXPECT_EQ(undos, 0);
  controller.setTool(ViewportTool::Measure);
  context.guiCapturingKeyboard = true;
  backspace();
  EXPECT_EQ(undos, 0);
  context.guiCapturingKeyboard = false;
  backspace();
  EXPECT_EQ(undos, 1);
  EXPECT_EQ(controller.state().tool, ViewportTool::Measure);
}

TEST_F(ViewportMeasurementInput, EditorReviewChordsLeaveTheViewportUnchanged) {
  std::vector<std::string> messages;
  context.setStatusMessage = [&](std::string message) { messages.push_back(std::move(message)); };
  input.handleKey(GLFW_KEY_LEFT_CONTROL, GLFW_PRESS);
  input.handleKey(GLFW_KEY_F, GLFW_PRESS);
  input.handleKey(GLFW_KEY_F, GLFW_RELEASE);
  input.handleKey(GLFW_KEY_LEFT_CONTROL, GLFW_RELEASE);
  controller.process(context);
  input.handleKey(GLFW_KEY_LEFT_CONTROL, GLFW_PRESS);
  input.handleKey(GLFW_KEY_LEFT_SHIFT, GLFW_PRESS);
  input.handleKey(GLFW_KEY_E, GLFW_PRESS);
  input.handleKey(GLFW_KEY_E, GLFW_RELEASE);
  controller.process(context);
  EXPECT_TRUE(messages.empty());
  EXPECT_EQ(controller.state().tool, ViewportTool::Select);

  input.handleKey(GLFW_KEY_LEFT_SHIFT, GLFW_RELEASE);
  input.handleKey(GLFW_KEY_LEFT_CONTROL, GLFW_RELEASE);
  controller.process(context);
  input.handleKey(GLFW_KEY_E, GLFW_PRESS);
  controller.process(context);
  EXPECT_EQ(controller.state().tool, ViewportTool::Rotate);
}

TEST_F(ViewportMeasurementInput, FocusedPanelDoesNotSwallowClicksInTheViewport) {
  controller.setTool(ViewportTool::Measure);
  int picks = 0;
  context.selectAtCursor = [&](double, double) { ++picks; };
  context.guiCapturingKeyboard = true;
  const auto click = [&] {
    input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
    input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
    controller.process(context);
  };

  click();
  EXPECT_EQ(picks, 1);
  context.guiCapturingMouse = true;
  click();
  EXPECT_EQ(picks, 1);
}

TEST_F(ViewportMeasurementInput, ReleasedKeyboardFocusAllowsFramingWhilePointerIsOverAPanel) {
  std::vector<std::string> messages;
  context.setStatusMessage = [&](std::string message) { messages.push_back(std::move(message)); };
  context.guiCapturingMouse = true;
  context.guiCapturingKeyboard = true;
  const auto frame = [&] {
    input.handleKey(GLFW_KEY_F, GLFW_PRESS);
    input.handleKey(GLFW_KEY_F, GLFW_RELEASE);
    controller.process(context);
  };

  frame();
  EXPECT_TRUE(messages.empty());
  context.guiCapturingKeyboard = false;
  frame();
  EXPECT_EQ(messages, (std::vector<std::string>{"Camera framed selection"}));
}

TEST_F(ViewportMeasurementInput, RegionKeepsEveryBufferedCursorSampleAndOwnsUiCrossing) {
  controller.setTool(ViewportTool::Measure);
  std::vector<std::array<double, 2>> points;
  int committed = 0, clicked = 0;
  context.selectAtCursor = [&](double, double) { ++clicked; };
  context.measurementRegion = {
      .begin = [&](double x, double y) { points.push_back({x, y}); return true; },
      .update = [&](double x, double y) { points.push_back({x, y}); },
      .commit = [&] { ++committed; }};
  input.enqueueMouseDelta(17, 29);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
  input.enqueueMouseDelta(26, 50);
  input.enqueueMouseDelta(33, 48);
  controller.process(context);
  EXPECT_EQ(controller.state().gesture, ViewportGesture::MeasurementRegion);
  context.guiCapturingMouse = true;
  input.enqueueMouseDelta(36, 63);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
  input.enqueueMouseDelta(80, 90);
  controller.process(context);
  EXPECT_EQ(points, (std::vector<std::array<double, 2>>{{17, 29}, {26, 50}, {33, 48}, {36, 63}}));
  EXPECT_EQ(committed, 1);
  EXPECT_EQ(clicked, 0);
  EXPECT_EQ(controller.state().gesture, ViewportGesture::None);
}

TEST_F(ViewportMeasurementInput, RegionCancelsWithoutApplyingOnEscapeOrFocusLoss) {
  controller.setTool(ViewportTool::Measure);
  int committed = 0, cancelled = 0;
  context.measurementRegion = {.begin = [](double, double) { return true; },
      .commit = [&] { ++committed; }, .cancel = [&] { ++cancelled; }};
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
  controller.process(context);
  input.handleKey(GLFW_KEY_ESCAPE, GLFW_PRESS);
  controller.process(context);
  EXPECT_EQ(controller.state().tool, ViewportTool::Measure);
  EXPECT_EQ(controller.state().gesture, ViewportGesture::None);
  input.handleKey(GLFW_KEY_ESCAPE, GLFW_RELEASE);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
  controller.process(context);
  input.handleMouseButton(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
  controller.process(context);
  input.handleWindowFocus(false);
  controller.process(context);
  EXPECT_EQ(controller.state().gesture, ViewportGesture::None);
  EXPECT_EQ(committed, 0);
  EXPECT_EQ(cancelled, 2);
}

TEST(MeasurementRegionBoxInput, DragsCenterResizesAgainstOppositeFaceAndRotatesOnTheLocalAxis) {
  using namespace container::renderer;
  const glm::dmat4 viewProjection = glm::dmat4(container::math::orthoRH_ReverseZ(-10, 10, -10, 10, 0.1f, 40.0f)) *
      glm::lookAt(glm::dvec3(0, 0, 12), glm::dvec3(0), glm::dvec3(0, 1, 0));
  const glm::dvec2 extent(200, 200);
  const MeasurementRegionBox initial{.dimensions = glm::dvec3(4, 4, 2)};
  const auto gizmo = BuildMeasurementRegionBoxGizmo(initial);
  ASSERT_TRUE(gizmo);

  const auto center = BeginMeasurementRegionBoxDrag(initial, viewProjection, extent, {100, 100}, 7.0);
  ASSERT_TRUE(center);
  ASSERT_EQ(center->handle, MeasurementRegionBoxDrag::Handle::Center);
  const auto moved = UpdateMeasurementRegionBoxDrag(*center, {124, 112});
  ASSERT_TRUE(moved);
  EXPECT_LT(glm::length(moved->center - glm::dvec3(2.4, -1.2, 0)), 1e-6);

  const auto face = BeginMeasurementRegionBoxDrag(initial, viewProjection, extent, {120, 100}, 7.0);
  ASSERT_TRUE(face);
  ASSERT_EQ(face->handle, MeasurementRegionBoxDrag::Handle::Face);
  EXPECT_EQ(face->axis, 0u);
  const auto resized = UpdateMeasurementRegionBoxDrag(*face, {140, 100});
  ASSERT_TRUE(resized);
  EXPECT_NEAR(resized->dimensions.x, 6.0, 1e-6);
  EXPECT_NEAR(resized->center.x - resized->dimensions.x * 0.5, -2.0, 1e-8);

  const auto marker = ProjectMeasurementPoint(viewProjection, extent, gizmo->rotationRadials[2]);
  ASSERT_TRUE(marker);
  const auto rotate = BeginMeasurementRegionBoxDrag(initial, viewProjection, extent, marker->screenPixels, 7.0);
  ASSERT_TRUE(rotate);
  ASSERT_EQ(rotate->handle, MeasurementRegionBoxDrag::Handle::Rotation);
  EXPECT_EQ(rotate->axis, 2u);
  const auto radial = gizmo->rotationRadials[2];
  const auto rotated = UpdateMeasurementRegionBoxDrag(*rotate,
      marker->screenPixels + glm::dvec2(-radial.y, -radial.x) * (10.0 * glm::radians(45.0)));
  ASSERT_TRUE(rotated);
  EXPECT_NEAR(rotated->rotationDegrees.z, 45.0, 1e-5);
  EXPECT_EQ(rotated->center, initial.center);
  EXPECT_EQ(rotated->dimensions, initial.dimensions);
}
} // namespace
