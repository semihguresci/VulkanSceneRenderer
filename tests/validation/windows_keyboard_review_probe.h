#pragma once

// This header is included exclusively by the private Application.cpp copy
// built by the Windows release regression. It sends input messages through
// the running GLFW window and records passive observations after real frames.
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include "Container/utility/RendererDiagnosticsLogs.h"
#include "windows_keyboard_review_observation.h"

#include <Windows.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace keyboard_review_test {

inline std::string diagnosticsClipboard;
inline unsigned diagnosticsClipboardCopies{};

class Playback {
 public:
  void beforeFrame(GLFWwindow *window, container::renderer::RendererFrontend &renderer) {
    if (!command_) {
      std::ifstream input("keyboard-request-" + std::to_string(sequence_) + ".json");
      if (!input) return;
      command_ = nlohmann::json::parse(input);
      action_ = command_->at("action").get<std::string>();
      frame_ = 0;
      if (!focused_) {
        // Report focus only to our hidden window. Do not activate it on the
        // desktop or send input to any other process.
        SendMessageW(glfwGetWin32Window(window), WM_SETFOCUS, 0, 0);
        focused_ = true;
      }
    }

    const HWND native = glfwGetWin32Window(window);
    if (action_ == "keys") {
      const auto keys = command_->at("keys").get<std::vector<UINT>>();
      if (frame_ == 0) {
        for (UINT key : keys) DispatchKey(native, key, true);
      } else {
        for (auto key = keys.rbegin(); key != keys.rend(); ++key) DispatchKey(native, *key, false);
      }
    } else if (action_ == "click") {
      const auto position = command_->at("position").get<std::array<int, 2>>();
      const auto location = MAKELPARAM(position[0], position[1]);
      // GLFW polls the real cursor for a hidden window. Supply the intended
      // client position after backend polling without moving the desktop cursor.
      const auto origin = ImGui::GetMainViewport()->Pos;
      replayMousePosition = ImVec2(origin.x + position[0], origin.y + position[1]);
      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);
      if (frame_ == 2) SendMessageW(native, WM_LBUTTONUP, 0, location);
    } else if (action_ == "wheel") {
      const auto position = command_->at("position").get<std::array<int, 2>>();
      const auto origin = ImGui::GetMainViewport()->Pos;
      replayMousePosition = ImVec2(origin.x + position[0], origin.y + position[1]);
      POINT screen{position[0], position[1]};
      ClientToScreen(native, &screen);
      if (frame_ == 1)
        SendMessageW(native, WM_MOUSEWHEEL, MAKEWPARAM(0, command_->at("delta").get<int>() * WHEEL_DELTA),
                     MAKELPARAM(screen.x, screen.y));
    } else if (action_ == "text") {
      SendText(native, command_->at("text").get<std::string>());
    } else if (action_ == "seed-diagnostics-logs" && frame_ == 0) {
      using container::log::RendererDiagnosticsSeverity;
      using container::log::recordRendererDiagnosticsValidationMessage;
      constexpr const char *message = "Diagnostics replay fixture: repeated warning\nFull message detail";
      recordRendererDiagnosticsValidationMessage(RendererDiagnosticsSeverity::Warning, message);
      recordRendererDiagnosticsValidationMessage(RendererDiagnosticsSeverity::Warning, message);
    } else if (action_ == "screenshot") {
      renderer.requestScreenshot(command_->at("path").get<std::string>());
    } else if (action_ == "window-size") {
      const auto size = command_->at("size").get<std::array<int, 2>>();
      glfwSetWindowSize(window, size[0], size[1]);
    } else if (action_ == "window-position") {
      const auto position = command_->at("position").get<std::array<int, 2>>();
      glfwSetWindowPos(window, position[0], position[1]);
    } else if (action_ == "window-decoration") {
      glfwSetWindowAttrib(window, GLFW_DECORATED, command_->at("decorated").get<bool>() ? GLFW_TRUE : GLFW_FALSE);
    } else if (action_ == "diagnostics-size") {
      const auto size = command_->at("size").get<std::array<float, 2>>();
      auto *panel = ImGui::FindWindowByName("###Renderer Telemetry");
      if (!panel) throw std::runtime_error("The diagnostics test needs an open panel");
      if (panel->DockId)
        ImGui::DockContextProcessUndockWindow(ImGui::GetCurrentContext(), panel);
      ImGui::SetWindowSize("###Renderer Telemetry", {size[0], size[1]});
      if (command_->contains("position")) {
        const auto position = command_->at("position").get<std::array<float, 2>>();
        ImGui::SetWindowPos("###Renderer Telemetry", {position[0], position[1]});
      }
      ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext *, const char *text) {
        diagnosticsClipboard = text;
        ++diagnosticsClipboardCopies;
      };
    } else if (action_ == "close") {
      glfwSetWindowShouldClose(window, GLFW_TRUE);
    }
  }

  void afterFrame(GLFWwindow *window, container::renderer::RendererFrontend &renderer) {
    if (!command_) return;
    ++frame_;
    if (action_ == "keys" && frame_ < 2) return;
    if ((action_ == "click" || action_ == "wheel") && frame_ < 3) return;
    if (action_ == "wait" && frame_ < command_->value("frames", 1u)) return;
    if (action_ == "telemetry") renderer.writeCaptureTelemetry(command_->at("path").get<std::string>());

    nlohmann::json result{{"action", action_}, {"nativeDpi", GetDpiForWindow(glfwGetWin32Window(window))}};
    int nativeWidth = 0, nativeHeight = 0;
    glfwGetWindowSize(window, &nativeWidth, &nativeHeight);
    result["nativeClientSize"] = {nativeWidth, nativeHeight};
    if (const auto *context = ImGui::GetCurrentContext()) {
      result["styleScale"] = context->Style.FontScaleDpi;
      result["keyboardNavigation"] = (context->IO.ConfigFlags & ImGuiConfigFlags_NavEnableKeyboard) != 0;
      result["navId"] = context->NavId;
      result["activeId"] = context->ActiveId;
      result["focusVisible"] = context->NavCursorVisible;
      result["wantTextInput"] = context->IO.WantTextInput;
      result["navWindow"] = context->NavWindow ? context->NavWindow->Name : "";
      if (const auto *diagnostics = ImGui::FindWindowByName("###Renderer Telemetry")) {
        result["diagnosticsVisible"] = diagnostics->LastFrameActive == context->FrameCount &&
            !diagnostics->Hidden && !diagnostics->Collapsed;
        result["diagnosticsSize"] = {diagnostics->Size.x, diagnostics->Size.y};
        result["diagnosticsPosition"] = {diagnostics->Pos.x, diagnostics->Pos.y};
        result["diagnosticsDocked"] = diagnostics->DockId != 0;
        result["diagnosticsDockId"] = diagnostics->DockId;
        result["diagnosticsMinSize"] = {context->Style.WindowMinSize.x, context->Style.WindowMinSize.y};
      }
      if (diagnosticsTimingGuiFrame == context->FrameCount)
        result["diagnosticsTiming"] = diagnosticsTiming;
      if (diagnosticsSectionFrame == context->FrameCount)
        result["diagnosticsSection"] = diagnosticsSection;
      if (diagnosticsOverviewFrame == context->FrameCount)
        result["diagnosticsOverview"] = diagnosticsOverview;
      if (diagnosticsLogsFrame == context->FrameCount)
        result["diagnosticsLogs"] = diagnosticsLogs;
      if (cameraPlacementFrame == context->FrameCount)
        result["cameraPlacement"] = cameraPlacement;
      if (diagnosticsWindowDetailsFrame == context->FrameCount) {
        int framebufferWidth = 0, framebufferHeight = 0;
        glfwGetFramebufferSize(window, &framebufferWidth, &framebufferHeight);
        result["nativeFramebufferSize"] = {framebufferWidth, framebufferHeight};
        const auto native = glfwGetWin32Window(window);
        result["nativeWindowDecorated"] = (GetWindowLongPtrW(native, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
        result["nativeWindowVisible"] = IsWindowVisible(native) != FALSE;
        int windowX = 0, windowY = 0;
        glfwGetWindowPos(window, &windowX, &windowY);
        result["nativeWindowPosition"] = {windowX, windowY};
        result["nativeVirtualDesktopLeft"] = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const auto display = MonitorFromWindow(native, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof(monitor);
        if (display && GetMonitorInfoW(display, &monitor)) {
          result["nativeMonitorMode"] = {monitor.rcMonitor.right - monitor.rcMonitor.left,
                                         monitor.rcMonitor.bottom - monitor.rcMonitor.top};
          result["nativeMonitorWorkArea"] = {monitor.rcWork.right - monitor.rcWork.left,
                                             monitor.rcWork.bottom - monitor.rcWork.top};
          DEVMODEW mode{};
          mode.dmSize = sizeof(mode);
          if (EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
              (mode.dmFields & DM_DISPLAYFREQUENCY) && mode.dmDisplayFrequency > 1)
            result["nativeMonitorRefreshHz"] = mode.dmDisplayFrequency;
        }
        result["diagnosticsWindowDetails"] = diagnosticsWindowDetails;
      }
      if (nativeWidgetsFrame == context->FrameCount) {
        const auto *viewport = ImGui::GetMainViewport();
        result["editorWorkRect"] = {viewport->WorkPos.x, viewport->WorkPos.y, viewport->WorkSize.x, viewport->WorkSize.y};
        for (const auto &[label, rectangle] : nativeWidgets) {
          const auto center = rectangle.GetCenter();
          result["nativeWidgets"][label] = {center.x, center.y};
        }
        if (const auto *controls = ImGui::FindWindowByName("Scene Controls"))
          result["sceneControlsGeometry"] = {controls->DockId, controls->Pos.x, controls->Pos.y,
                                              controls->Size.x, controls->Size.y};
      }
      if (passDetailsFrame == context->FrameCount)
        result["passDetails"] = passDetails;
      if (passSearchFrame == context->FrameCount)
        result["passSearch"] = passSearch;
      if (const auto focus = widgetLabels.find(context->NavId); focus != widgetLabels.end())
        result["focusedWidget"] = focus->second;
      result["frame"] = context->FrameCount;
    }
    if (!inspectedProperty.is_null()) result["property"] = inspectedProperty;
    if (!renderedMeasurement.is_null()) result["measurement"] = renderedMeasurement;
    if (diagnosticsClipboardCopies) {
      result["diagnosticsClipboard"] = diagnosticsClipboard;
      result["diagnosticsClipboardCopies"] = diagnosticsClipboardCopies;
    }
    std::ofstream reply("keyboard-result-" + std::to_string(sequence_) + ".json", std::ios::binary);
    reply << result.dump() << '\n';
    replayMousePosition.reset();
    command_.reset();
    ++sequence_;
  }

 private:
  void DispatchKey(HWND native, UINT key, bool pressed) {
    if (key >= keys_.size()) throw std::runtime_error("Invalid Windows virtual key in test");
    keys_[key] = pressed;
    std::array<BYTE, 256> previous{};
    if (!GetKeyboardState(previous.data())) throw std::runtime_error("Could not read Windows test key state");
    auto state = previous;
    for (size_t index = 0; index < keys_.size(); ++index) {
      if (keys_[index]) state[index] |= 0x80;
    }
    if (!pressed) state[key] &= 0x7f;
    state[VK_LCONTROL] = state[VK_CONTROL];
    state[VK_LSHIFT] = state[VK_SHIFT];
    if (!SetKeyboardState(state.data())) throw std::runtime_error("Could not stage Windows test key state");
    const auto scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    uint32_t parameters = 1u | ((scan & 0xffu) << 16u);
    if (scan & 0xff00u) parameters |= 1u << 24u;
    if (!pressed) parameters |= 3u << 30u;
    SendMessageW(native, pressed ? WM_KEYDOWN : WM_KEYUP, key, parameters);
    SetKeyboardState(previous.data());
  }

  static void SendText(HWND native, const std::string &text) {
    if (text.empty()) return;
    const auto size = static_cast<int>(text.size());
    const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
    if (count <= 0) throw std::runtime_error("Keyboard test input is not UTF-8");
    std::wstring converted(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, converted.data(), count);
    for (wchar_t character : converted) SendMessageW(native, WM_CHAR, character, 1);
  }

  std::array<bool, 256> keys_{};
  std::optional<nlohmann::json> command_;
  std::string action_;
  uint32_t sequence_{1};
  uint32_t frame_{};
  bool focused_{};
};

} // namespace keyboard_review_test
