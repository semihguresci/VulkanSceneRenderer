#include <Container/ecs/World.h>
#include <Container/renderer/debug/DebugRenderState.h>
#include <Container/renderer/picking/RenderSurfaceInteractionController.h>
#include <Container/renderer/scene/CameraController.h>
#include <Container/utility/AllocationManager.h>
#include <Container/utility/InputManager.h>
#include <Container/utility/SceneGraph.h>
#include <Container/utility/SwapChainManager.h>
#include <Container/common/CommonGLFW.h>

#include <gtest/gtest.h>

#include <array>
#include <stdexcept>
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
} // namespace
