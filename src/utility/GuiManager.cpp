#include "Container/utility/GuiManager.h"
#include "BimRelationshipWidgets.h"
#include "GltfXmpInspector.h"
#include "Container/app/RendererLightingSettings.h"
#include "Container/utility/OpenVdbAuthoring.h"

#include "Container/geometry/OpenVdbLoader.h"
#include "Container/geometry/GltfMergePlacement.h"
#include "Container/geometry/IfcFederationIdentity.h"
#include "Container/renderer/bim/BimCoordinationOverlay.h"
#include "Container/renderer/bim/BimFloorPlanDisplay.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/MeasurementRegionBoxGizmo.h"
#include "Container/renderer/bim/BimSemanticColorMode.h"
#include "Container/renderer/core/GpuHardwareMonitor.h"
#include "Container/renderer/core/RenderTechnique.h"
#include "Container/renderer/core/RendererTelemetry.h"
#include "Container/renderer/effects/DisplayGradePreset.h"
#include "Container/renderer/lighting/SkyPreset.h"
#include "Container/renderer/pathtracing/ReferenceFireflyClamp.h"
#include "Container/renderer/scene/ScenePrimitives.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/BcfArchiveFiles.h"
#include "Container/utility/BcfArchiveMerge.h"
#include "Container/utility/BcfViewpoint.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/TransformScale.h"
#include <glm/gtc/type_ptr.hpp>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_vulkan.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <nlohmann/json.hpp>
#include <vulkan/vulkan.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Container/common/CommonGLFW.h"
#include "Container/common/CommonMath.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneGraph.h"
#include "Container/utility/SceneNodeAuthoringPolicy.h"

#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#endif

namespace container::ui {

using container::gpu::kMaxDeferredPointLights;
using container::gpu::LightingData;
using container::gpu::LightingSettings;
using container::app::RendererLightingSetting;
using container::app::rendererLightingSetting;
using container::renderer::EditableLightEntity;
using container::renderer::EditableLightId;
using container::renderer::EditableLightSource;
using container::renderer::EditableLightType;
using container::renderer::ScenePrimitiveKind;

namespace {
constexpr const char* kEditorDockspace = "VulkanSceneRenderer Workspace";
constexpr const char* kRendererDiagnosticsWindow = "Renderer Diagnostics###Renderer Telemetry";
constexpr const char* kRendererDiagnosticsShortcut = "Ctrl+Shift+D";
constexpr float kEditorCommandPadding = 5.0f;
constexpr float kEditorStatusPadding = 4.0f;

std::filesystem::path userEditorLayoutDirectory() {
#ifdef _WIN32
  const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
  if (!length || length > 32768) return {};
  std::wstring value(length, L'\0');
  const DWORD copied = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), length);
  if (!copied || copied >= length) return {};
  value.resize(copied);
  return std::filesystem::path(std::move(value)) / "VulkanSceneRenderer";
#else
  if (const auto* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && std::filesystem::path(xdg).is_absolute())
    return std::filesystem::path(xdg) / "VulkanSceneRenderer";
  if (const auto* home = std::getenv("HOME"); home && std::filesystem::path(home).is_absolute())
    return std::filesystem::path(home) / ".config" / "VulkanSceneRenderer";
  return {};
#endif
}

std::filesystem::path editorLayoutFile(const std::filesystem::path& requested) {
  namespace fs = std::filesystem;
  constexpr auto legacyName = "imgui.ini";
  std::error_code error;
  if (requested.empty() && fs::is_regular_file(legacyName, error)) return legacyName;
  const auto defaultDirectory = requested.empty() ? userEditorLayoutDirectory() : fs::path{};
  if (requested.empty() && !defaultDirectory.is_absolute()) return legacyName;
  auto path = requested.empty() ? defaultDirectory / legacyName : fs::absolute(requested);
  auto extension = util::pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  if (extension != ".ini") throw std::invalid_argument("The editor layout requires an .ini file.");
  error.clear();
  if (fs::exists(path, error) && !fs::is_regular_file(path, error)) {
    if (requested.empty()) return {};
    throw std::invalid_argument("The editor layout path does not refer to an INI file.");
  }
  fs::create_directories(path.parent_path(), error);
  if (error) {
    if (requested.empty()) return {};
    throw std::runtime_error("Could not prepare the editor layout directory: " + error.message());
  }
  return path.lexically_normal();
}

// The backend writes widget vertex colors directly to the color attachment.
// Author the palette in display sRGB and let sRGB attachments do the encoding.
void ApplyEditorStyle(VkFormat colorFormat, float dpiScale) {
  const bool linearOutput = colorFormat == VK_FORMAT_B8G8R8A8_SRGB ||
      colorFormat == VK_FORMAT_R8G8B8A8_SRGB || colorFormat == VK_FORMAT_A8B8G8R8_SRGB_PACK32 ||
      colorFormat == VK_FORMAT_R16G16B16A16_SFLOAT;
  const auto color = [linearOutput](uint32_t rgb, float alpha = 1.0f) {
    const auto channel = [linearOutput, rgb](unsigned shift) {
      const float value = float((rgb >> shift) & 0xffu) / 255.f;
      if (!linearOutput) return value;
      return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    return ImVec4(channel(16), channel(8), channel(0), alpha);
  };

  ImGuiStyle style{};
  ImGui::StyleColorsDark(&style);
  style.WindowPadding = {12.f, 10.f};
  style.FramePadding = {9.f, 5.f};
  style.ItemSpacing = {7.f, 6.f};
  style.ItemInnerSpacing = {6.f, 4.f};
  style.CellPadding = {8.f, 4.f};
  style.IndentSpacing = 16.f;
  style.ScrollbarSize = 12.f;
  style.GrabMinSize = 12.f;
  style.ImageBorderSize = 1.f;
  style.WindowRounding = 4.f;
  style.ChildRounding = 4.f;
  style.FrameRounding = 3.f;
  style.PopupRounding = 6.f;
  style.ScrollbarRounding = 4.f;
  style.GrabRounding = 4.f;
  style.TabRounding = 4.f;
  style.SeparatorTextPadding = {0.f, 6.f};
  style.SeparatorTextBorderSize = 1.f;
  style.DockingSeparatorSize = 3.f;
  style.WindowBorderSize = 1.f;
  style.PopupBorderSize = 1.f;
  constexpr uint32_t canvas = 0x14181E;
  constexpr uint32_t panel = 0x1D232B;
  constexpr uint32_t control = 0x29323D;
  constexpr uint32_t divider = 0x35414E;
  constexpr uint32_t hover = 0x394A5D;
  constexpr uint32_t selection = 0x234B77;
  constexpr uint32_t accent = 0x7CB9FF;
  auto& colors = style.Colors;
  colors[ImGuiCol_Text] = color(0xE7ECF4);
  colors[ImGuiCol_TextDisabled] = color(0xAAB4C2);
  colors[ImGuiCol_WindowBg] = color(panel);
  colors[ImGuiCol_ChildBg] = color(canvas, 0.15f);
  colors[ImGuiCol_PopupBg] = color(panel);
  colors[ImGuiCol_Border] = color(divider);
  colors[ImGuiCol_TitleBg] = color(canvas);
  colors[ImGuiCol_TitleBgActive] = color(control);
  colors[ImGuiCol_TitleBgCollapsed] = color(panel, 0.95f);
  colors[ImGuiCol_MenuBarBg] = color(canvas);
  colors[ImGuiCol_FrameBg] = color(control);
  colors[ImGuiCol_FrameBgHovered] = color(hover);
  colors[ImGuiCol_FrameBgActive] = color(selection);
  colors[ImGuiCol_Button] = color(control);
  colors[ImGuiCol_ButtonHovered] = color(hover);
  colors[ImGuiCol_ButtonActive] = color(selection);
  colors[ImGuiCol_Header] = color(control);
  colors[ImGuiCol_HeaderHovered] = color(hover);
  colors[ImGuiCol_HeaderActive] = color(selection);
  colors[ImGuiCol_ScrollbarBg] = color(canvas, 0.7f);
  colors[ImGuiCol_ScrollbarGrab] = color(divider);
  colors[ImGuiCol_ScrollbarGrabHovered] = color(0x586476);
  colors[ImGuiCol_ScrollbarGrabActive] = color(0x7C8DA4);
  colors[ImGuiCol_CheckMark] = color(accent);
  colors[ImGuiCol_SliderGrab] = color(0x699CE5);
  colors[ImGuiCol_SliderGrabActive] = color(accent);
  colors[ImGuiCol_Separator] = color(divider);
  colors[ImGuiCol_SeparatorHovered] = color(0x699CE5);
  colors[ImGuiCol_SeparatorActive] = color(accent);
  colors[ImGuiCol_ResizeGrip] = color(divider, 0.75f);
  colors[ImGuiCol_ResizeGripHovered] = color(0x699CE5);
  colors[ImGuiCol_ResizeGripActive] = color(accent);
  colors[ImGuiCol_Tab] = color(control);
  colors[ImGuiCol_TabHovered] = color(hover);
  colors[ImGuiCol_TabSelected] = color(selection);
  colors[ImGuiCol_TabSelectedOverline] = color(accent);
  colors[ImGuiCol_TabDimmed] = color(canvas);
  colors[ImGuiCol_TabDimmedSelected] = color(control);
  colors[ImGuiCol_TabDimmedSelectedOverline] = color(0x699CE5);
  colors[ImGuiCol_DockingPreview] = color(accent, 0.55f);
  colors[ImGuiCol_DockingEmptyBg] = color(canvas);
  colors[ImGuiCol_TableHeaderBg] = color(control);
  colors[ImGuiCol_TableBorderStrong] = color(divider);
  colors[ImGuiCol_TableBorderLight] = color(divider, 0.48f);
  colors[ImGuiCol_TableRowBgAlt] = color(control, 0.55f);
  colors[ImGuiCol_TextSelectedBg] = color(selection);
  colors[ImGuiCol_NavCursor] = color(0xBFE2FF);
  colors[ImGuiCol_NavWindowingHighlight] = color(0xBFE2FF);
  colors[ImGuiCol_NavWindowingDimBg] = color(canvas, 0.36f);
  colors[ImGuiCol_ModalWindowDimBg] = color(canvas, 0.70f);
  style.ScaleAllSizes(dpiScale);
  style.FontScaleDpi = dpiScale;
  ImGui::GetStyle() = style;
}

void LoadEditorFont() {
  std::filesystem::path fontPath;
#if defined(_WIN32)
  if (const char* windows = std::getenv("WINDIR"))
    fontPath = std::filesystem::path(windows) / "Fonts" / "segoeui.ttf";
#elif defined(__linux__)
  fontPath = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
#endif
  ImFontConfig font{};
  font.SizePixels = 14.0f;
  auto& atlas = *ImGui::GetIO().Fonts;
  std::error_code error;
  if (std::filesystem::is_regular_file(fontPath, error)) {
    const auto filename = container::util::pathToUtf8(fontPath);
    if (atlas.AddFontFromFileTTF(filename.c_str(), font.SizePixels, &font))
      return;
  }
  atlas.AddFontDefaultVector(&font);
}

constexpr std::string_view kSampleModelsRelativeRoot =
    "models/glTF-Sample-Models/2.0";

constexpr std::array<const char *, 3> kImportScaleLabels = {{
    "1x",
    "10x",
    "100x",
}};

constexpr std::array<float, 3> kImportScaleValues = {{
    1.0f,
    10.0f,
    100.0f,
}};

struct DisplayModeDefinition {
  GBufferViewMode mode;
  const char *label;
};

constexpr std::array<DisplayModeDefinition, 17> kDisplayModeDefinitions = {{
    {GBufferViewMode::Lit, "Lit"},
    {GBufferViewMode::Albedo, "Albedo"},
    {GBufferViewMode::Normals, "Normals"},
    {GBufferViewMode::Material, "Material"},
    {GBufferViewMode::Depth, "Depth"},
    {GBufferViewMode::Emissive, "Emissive"},
    {GBufferViewMode::Transparency, "Transparency"},
    {GBufferViewMode::Revealage, "Revealage"},
    {GBufferViewMode::CaptureCoverage, "Capture Coverage"},
    {GBufferViewMode::CaptureOverlap, "Capture Overlap"},
    {GBufferViewMode::CaptureOcclusion, "Capture Occlusion"},
    {GBufferViewMode::Overview, "Overview"},
    {GBufferViewMode::SurfaceNormals, "Surface Normals"},
    {GBufferViewMode::ObjectSpaceNormals, "Object Normals"},
    {GBufferViewMode::ShadowCascades, "Shadow Cascades"},
    {GBufferViewMode::TileLightHeatMap, "Tile Light Heat Map"},
    {GBufferViewMode::ShadowTexelDensity, "Shadow Texel Density"},
}};

struct KnownSampleAsset {
  const char *label;
  const char *relativePath;
};

struct KnownSampleDirectory {
  const char *labelPrefix;
  const char *relativePath;
};

struct DiscoveredSampleAsset {
  std::string label;
  std::filesystem::path path;
};

constexpr std::array<KnownSampleAsset, 4> kKnownAuxiliarySampleAssets = {{
    {"USD / Kitchen Set",
     "models/OpenUSD-Sample-Assets/Kitchen_set/Kitchen_set.usd"},
    {"USD / Kitchen Set Instanced",
     "models/OpenUSD-Sample-Assets/Kitchen_set/Kitchen_set_instanced.usd"},
    {"USD / Point Instanced Med City",
     "models/OpenUSD-Sample-Assets/PointInstancedMedCity/"
     "PointInstancedMedCity.usd"},
    {"IFC / Tessellated Item",
     "models/buildingSMART-Sample-Test-Files/IFC 4.0.2.1 (IFC 4)/ISO Spec - "
     "ReferenceView_V1.2/tessellated-item.ifc"},
}};

constexpr std::array<KnownSampleDirectory, 3> kKnownAuxiliarySampleDirectories =
    {{
        {"IFC5", "models/buildingSMART-IFC5-development/examples"},
        {"IFC", "models/buildingSMART-Sample-Test-Files"},
        {"OpenVDB", "models/OpenVDB"},
    }};

std::string ToLowerAscii(std::string value) {
  std::ranges::transform(value, value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

std::string TrimAscii(std::string_view value) {
  size_t first = 0u;
  while (first < value.size() &&
         std::isspace(static_cast<unsigned char>(value[first])) != 0) {
    ++first;
  }
  size_t last = value.size();
  while (last > first &&
         std::isspace(static_cast<unsigned char>(value[last - 1u])) != 0) {
    --last;
  }
  return std::string(value.substr(first, last - first));
}

std::vector<std::string> SplitBcfTopicLabels(std::string_view value) {
  std::vector<std::string> labels;
  size_t start = 0u;
  for (size_t i = 0u; i <= value.size(); ++i) {
    if (i != value.size() && value[i] != ',' && value[i] != ';') {
      continue;
    }
    std::string label = TrimAscii(value.substr(start, i - start));
    if (!label.empty() && !std::ranges::contains(labels, label)) {
      labels.push_back(std::move(label));
    }
    start = i + 1u;
  }
  return labels;
}

std::string WrapLongPathForImGui(std::string_view text) {
  constexpr size_t kPathTooltipSoftBreakColumns = 32u;
  constexpr size_t kPathTooltipHardBreakColumns = 48u;

  std::string wrapped;
  wrapped.reserve(text.size() + text.size() / kPathTooltipSoftBreakColumns);
  size_t column = 0u;
  size_t unbrokenRun = 0u;
  for (size_t i = 0u; i < text.size(); ++i) {
    const char c = text[i];
    wrapped.push_back(c);

    if (c == '\n') {
      column = 0u;
      unbrokenRun = 0u;
      continue;
    }

    ++column;
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      unbrokenRun = 0u;
      continue;
    }
    ++unbrokenRun;

    const bool pathSeparator = c == '\\' || c == '/';
    const bool softPathBreak =
        pathSeparator && column >= kPathTooltipSoftBreakColumns;
    const bool hardTokenBreak = unbrokenRun >= kPathTooltipHardBreakColumns;
    if ((softPathBreak || hardTokenBreak) && i + 1u < text.size()) {
      wrapped.push_back('\n');
      column = 0u;
      unbrokenRun = 0u;
    }
  }
  return wrapped;
}

void ShowWrappedTooltip(std::string_view text) {
  if (text.empty()) {
    return;
  }

  constexpr float kMaxWidthEm = 48.0f;
  constexpr float kMinWidthEm = 20.0f;
  const float fontSize = std::max(ImGui::GetFontSize(), 1.0f);
  const ImGuiStyle &style = ImGui::GetStyle();
  const float desiredWidth = fontSize * kMaxWidthEm;
  float viewportMaxWidth = desiredWidth;
  if (const ImGuiViewport *viewport = ImGui::GetMainViewport()) {
    viewportMaxWidth =
        std::max(fontSize, viewport->WorkSize.x * 0.45f -
                               style.WindowPadding.x * 2.0f);
  }
  const float minimumWidth = std::min(fontSize * kMinWidthEm, viewportMaxWidth);
  const float wrapWidth =
      std::clamp(desiredWidth, minimumWidth, viewportMaxWidth);

  ImGui::SetNextWindowSizeConstraints(
      ImVec2(0.0f, 0.0f),
      ImVec2(wrapWidth + style.WindowPadding.x * 2.0f,
             std::numeric_limits<float>::max()));
  const std::string tooltipText = WrapLongPathForImGui(text);
  ImGui::BeginTooltip();
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
  ImGui::TextUnformatted(tooltipText.data(),
                         tooltipText.data() + tooltipText.size());
  ImGui::PopTextWrapPos();
  ImGui::EndTooltip();
}

void ShowItemTooltip(std::string_view text, ImGuiHoveredFlags flags = 0) {
  if (!text.empty() && ImGui::IsItemHovered(flags)) {
    ShowWrappedTooltip(text);
  }
}

std::string SingleLineDisplayText(std::string_view text) {
  std::string result(text);
  for (char &character : result)
    if (character == '\r' || character == '\n' || character == '\t')
      character = ' ';
  return result;
}

void DrawSingleLineBimText(std::string_view text) {
  if (text.find_first_of("\r\n\t") == std::string_view::npos) {
    const char *begin = text.empty() ? "" : text.data();
    ImGui::TextUnformatted(begin, begin + text.size());
  } else {
    const auto display = SingleLineDisplayText(text);
    ImGui::TextUnformatted(display.c_str());
  }
  ShowItemTooltip(text);
}

const void *BimElementMetadataSource(const BimInspectionState &inspection) {
  if (!inspection.hasScene)
    return nullptr;
  return inspection.metadataSource != nullptr ? inspection.metadataSource
                                              : inspection.elements.data();
}

std::string_view BimSelectionSetScope(const BimInspectionState &inspection) {
  return inspection.federated ? inspection.federationWorkspaceKey
                              : std::string_view(inspection.modelPath);
}

std::string_view BimDisplayedSourceId(std::string_view sourceId) {
  const auto scoped = container::geometry::ifc::SplitIfcFederationSourceId(sourceId);
  return scoped ? scoped->rawSourceId : sourceId;
}

void ScrollBimInputIntoViewOnFocusRequest() {
  const ImGuiContext &gui = *ImGui::GetCurrentContext();
  // Resolve the jump after navigation has activated the input. The focus
  // request itself only scrolls far enough to reveal the field.
  if (ImGui::IsItemActivated() && gui.NavActivateId == ImGui::GetItemID() &&
      (gui.NavActivateFlags & ImGuiActivateFlags_FromFocusApi)) {
    const float labelY = ImGui::GetItemRectMin().y - ImGui::GetWindowPos().y -
                         ImGui::GetTextLineHeightWithSpacing() - ImGui::GetStyle().ItemSpacing.y;
    ImGui::SetScrollFromPosY(labelY, 0.0f);
  }
}

void TextWrappedPathValue(std::string_view label, std::string_view value) {
  const std::string wrappedValue = WrapLongPathForImGui(value);
  if (label.empty()) {
    ImGui::TextWrapped("%s", wrappedValue.c_str());
    return;
  }
  ImGui::TextWrapped("%.*s: %s", static_cast<int>(label.size()), label.data(),
                     wrappedValue.c_str());
}

std::string SceneHierarchyNodeName(
    const container::scene::SceneGraph &sceneGraph, uint32_t nodeIndex) {
  const auto *node = sceneGraph.getNode(nodeIndex);
  if (node == nullptr) {
    return "Invalid node";
  }

  std::string label =
      node->name.empty() ? "Node " + std::to_string(nodeIndex) : node->name;
  label += " [" + std::to_string(nodeIndex) + "]";
  if (node->primitiveIndex != container::scene::SceneGraph::kInvalidNode) {
    label += " / Primitive " + std::to_string(node->primitiveIndex);
  }
  for (char &character : label)
    if (character == '\r' || character == '\n' || character == '\t')
      character = ' ';
  return label;
}

std::vector<uint32_t> SceneHierarchyDescendants(
    const container::scene::SceneGraph &sceneGraph, uint32_t ancestor) {
  struct SceneHierarchyVisitedNodes {
    std::vector<uint8_t> visited;

    explicit SceneHierarchyVisitedNodes(size_t nodeCount)
        : visited(nodeCount, 0u) {}

    bool mark(uint32_t nodeIndex) {
      if (nodeIndex >= visited.size() || visited[nodeIndex] != 0u) {
        return false;
      }
      visited[nodeIndex] = 1u;
      return true;
    }
  };

  std::vector<uint32_t> descendants;
  const auto *ancestorNode = sceneGraph.getNode(ancestor);
  if (ancestorNode == nullptr) {
    return descendants;
  }

  SceneHierarchyVisitedNodes visited(sceneGraph.nodeCount());
  visited.mark(ancestor);
  std::vector<uint32_t> stack = ancestorNode->children;
  while (!stack.empty()) {
    const uint32_t current = stack.back();
    stack.pop_back();
    if (!visited.mark(current)) {
      continue;
    }
    descendants.push_back(current);
    if (const auto *node = sceneGraph.getNode(current)) {
      stack.insert(stack.end(), node->children.begin(), node->children.end());
    }
  }
  std::ranges::sort(descendants);
  descendants.erase(std::ranges::unique(descendants).begin(),
                    descendants.end());
  return descendants;
}

bool SceneHierarchyContainsNode(const std::vector<uint32_t> &sortedNodes,
                                uint32_t nodeIndex) {
  return std::ranges::binary_search(sortedNodes, nodeIndex);
}

void RefreshSceneHierarchyParentCandidateCache(
    const container::scene::SceneGraph &sceneGraph, uint32_t nodeIndex,
    uint32_t currentParent,
    SceneHierarchyParentCandidateCacheState &candidateCache) {
  if (candidateCache.source == &sceneGraph &&
      candidateCache.identity == sceneGraph.identity() &&
      candidateCache.revision == sceneGraph.hierarchyRevision() &&
      candidateCache.nodeCount == sceneGraph.nodeCount() &&
      candidateCache.rootCount == sceneGraph.rootNodes().size() &&
      candidateCache.nodeIndex == nodeIndex &&
      candidateCache.currentParent == currentParent) {
    return;
  }

  candidateCache.source = &sceneGraph;
  candidateCache.identity = sceneGraph.identity();
  candidateCache.revision = sceneGraph.hierarchyRevision();
  candidateCache.nodeCount = sceneGraph.nodeCount();
  candidateCache.rootCount = sceneGraph.rootNodes().size();
  candidateCache.nodeIndex = nodeIndex;
  candidateCache.currentParent = currentParent;
  candidateCache.rows.clear();
  candidateCache.selectedRow =
      currentParent == container::scene::SceneGraph::kInvalidNode
          ? std::optional<size_t>{0u}
          : std::nullopt;
  candidateCache.rows.push_back(SceneHierarchyParentCandidateRow{
      .parent = std::nullopt,
      .label = "None",
      .selected = currentParent == container::scene::SceneGraph::kInvalidNode});

  const std::vector<uint32_t> descendants =
      SceneHierarchyDescendants(sceneGraph, nodeIndex);
  const size_t candidateLimit =
      std::min(sceneGraph.nodeCount(),
               static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
  candidateCache.rows.reserve(candidateLimit + 1u);
  for (size_t candidateIndex = 0u; candidateIndex < candidateLimit;
       ++candidateIndex) {
    const uint32_t candidate = static_cast<uint32_t>(candidateIndex);
    if (sceneGraph.isNodeRetired(candidate) || candidate == nodeIndex ||
        SceneHierarchyContainsNode(descendants, candidate)) {
      continue;
    }
    if (sceneGraph.getNode(candidate) == nullptr) {
      continue;
    }
    if (currentParent == candidate)
      candidateCache.selectedRow = candidateCache.rows.size();
    candidateCache.rows.push_back(SceneHierarchyParentCandidateRow{
        .parent = candidate,
        .label = SceneHierarchyNodeName(sceneGraph, candidate),
        .selected = currentParent == candidate});
  }
}

struct SceneHierarchyPanelActions {
  SceneHierarchyRowPopupState &rowPopup;
  uint32_t rootSceneNode{container::scene::SceneGraph::kInvalidNode};
  uint32_t selectedMeshNode{container::scene::SceneGraph::kInvalidNode};
  const std::function<void(uint32_t)> *selectSceneNode{nullptr};
  const std::function<void(uint32_t)> *focusSceneNode{nullptr};
  const std::function<void(uint32_t, bool)> *setSceneNodeVisible{nullptr};
  const std::function<void(uint32_t, std::optional<uint32_t>)>
      *reparentSceneNode{nullptr};
  const std::function<void(uint32_t, bool)> *setSceneNodeSelectable{nullptr};
  const std::function<void(uint32_t, bool)> *setSceneNodeHoverable{nullptr};
  const std::function<void(uint32_t, SceneNodeAuthoringAction)>
      *authorSceneNode{nullptr};
  SceneNodeInlineRenameUiState* inlineRename{nullptr};
  const std::function<void(uint32_t)>* beginInlineRename{nullptr};
  const std::function<void()>* commitInlineRename{nullptr};
  const std::function<void()>* cancelInlineRename{nullptr};
  const std::function<bool(uint32_t)>* linkedReadOnly{nullptr};
  const std::function<bool(uint32_t)>* canMakeLinkedEditable{nullptr};
  const std::function<void(std::optional<uint32_t>)> &setSceneIsolation;
  bool visibilityReadOnly{};
};

void CloseSceneHierarchyPopup(uint32_t id) {
  auto *context = ImGui::GetCurrentContext();
  if (!id || !context)
    return;
  for (int level = context->BeginPopupStack.Size;
       level < context->OpenPopupStack.Size; ++level) {
    if (context->OpenPopupStack[level].PopupId == id) {
      // Close the recorded popup and its children. Restoring focus from a
      // nested popup can dismiss its ancestors, so only do it at the root.
      ImGui::ClosePopupToLevel(level, level == 0);
      return;
    }
  }
}

void CancelInlineSceneRename(SceneNodeInlineRenameUiState& edit) {
  if (auto* context = ImGui::GetCurrentContext();
      context && edit.inputId && context->ActiveId == edit.inputId)
    ImGui::ClearActiveID();
  edit = {};
}

struct SceneHierarchyParentChange {
  bool requested{false};
  uint32_t nodeIndex{container::scene::SceneGraph::kInvalidNode};
  std::optional<uint32_t> parent{};
};

SceneHierarchyParentChange DrawSceneHierarchyParentCombo(
    const container::scene::SceneGraph &sceneGraph, uint32_t nodeIndex,
    const container::scene::SceneNode &node,
    const SceneHierarchyPanelActions &actions,
    SceneHierarchyParentCandidateCacheState &candidateCache) {
  SceneHierarchyParentChange change{};
  const bool canReparent = nodeIndex != actions.rootSceneNode;
  if (!canReparent) {
    ImGui::BeginDisabled();
  }

  const uint32_t currentParent = node.parent;
  const std::string parentPreview =
      currentParent == container::scene::SceneGraph::kInvalidNode
          ? "None"
          : SceneHierarchyNodeName(sceneGraph, currentParent);
  if (ImGui::BeginCombo("##SceneHierarchyParent", parentPreview.c_str())) {
    actions.rowPopup = {sceneGraph.identity(), sceneGraph.nodeIncarnation(nodeIndex), nodeIndex,
                        ImGui::GetCurrentContext()->BeginPopupStack.back().PopupId};
    candidateCache.popupOpen = true;
    RefreshSceneHierarchyParentCandidateCache(sceneGraph, nodeIndex,
                                              currentParent, candidateCache);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(std::min<size_t>(
        candidateCache.rows.size(),
        static_cast<size_t>(std::numeric_limits<int>::max()))));
    if (ImGui::IsWindowAppearing() && candidateCache.selectedRow &&
        *candidateCache.selectedRow <
            static_cast<size_t>(std::numeric_limits<int>::max()))
      clipper.IncludeItemByIndex(static_cast<int>(*candidateCache.selectedRow));
    while (clipper.Step() && !change.requested) {
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const auto &candidate = candidateCache.rows[static_cast<size_t>(row)];
        if (ImGui::Selectable(candidate.label.c_str(), candidate.selected)) {
          if (!candidate.selected) {
            change.requested = true;
            change.nodeIndex = nodeIndex;
            change.parent = candidate.parent;
          }
          ImGui::CloseCurrentPopup();
          break;
        }
        if (candidate.selected) {
          ImGui::SetItemDefaultFocus();
        }
        if (candidate.parent) {
          if (const auto *parent = sceneGraph.getNode(*candidate.parent))
            ShowItemTooltip(parent->name);
        }
      }
    }
    ImGui::EndCombo();
  }

  if (!canReparent) {
    ImGui::EndDisabled();
  }
  return change;
}

void DrawSceneHierarchyRow(
    const container::scene::SceneGraph &sceneGraph,
    const SceneHierarchyRow &row, float rowHeight,
    const SceneHierarchyPanelActions &actions,
    SceneHierarchyParentChange &parentChange,
    SceneHierarchyParentCandidateCacheState &candidateCache,
    SceneHierarchyCache &hierarchyCache) {
  const uint32_t nodeIndex = row.nodeIndex;
  const auto *node = sceneGraph.getNode(nodeIndex);
  if (node == nullptr || node->retired) {
    return;
  }
  const bool linkedReadOnly = actions.linkedReadOnly && *actions.linkedReadOnly &&
                              (*actions.linkedReadOnly)(nodeIndex);

  ImGui::PushID(static_cast<int>(nodeIndex));
  // Expansion is supplied by the hierarchy cache. Reuse the ImGui storage
  // slot across graph replacements, while isolating interactive widget IDs.
  const ImGuiID treeStorage = ImGui::GetID("##SceneHierarchyNode");
  const uint64_t graphIdentity = sceneGraph.identity();
  ImGui::PushID(static_cast<int>(graphIdentity >> 32));
  ImGui::PushID(static_cast<int>(graphIdentity));
  ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
  ImGui::TableNextColumn();
  const bool editing = actions.inlineRename && actions.inlineRename->active &&
                       actions.inlineRename->node == nodeIndex;
  ImGuiTreeNodeFlags flags =
      ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanFullWidth |
      ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_FramePadding;
  if (editing) flags &= ~ImGuiTreeNodeFlags_SpanFullWidth;
  if (!row.hasChildren)
    flags |= ImGuiTreeNodeFlags_Leaf;
  if (nodeIndex == actions.selectedMeshNode) {
    flags |= ImGuiTreeNodeFlags_Selected;
  }

  const float indent =
      static_cast<float>(row.depth) * ImGui::GetStyle().IndentSpacing;
  if (indent > 0.0f)
    ImGui::Indent(indent);
  ImGui::SetNextItemStorageID(treeStorage);
  ImGui::SetNextItemOpen(row.expanded, ImGuiCond_Always);
  const bool open = ImGui::TreeNodeEx("##SceneHierarchyNode", flags, "%s%s",
      editing ? "" : row.label.c_str(), !editing && linkedReadOnly ? " [Linked]" : "");
  if (row.hasChildren && open != row.expanded)
    hierarchyCache.setExpanded(nodeIndex, open);
  if (ImGui::IsItemClicked(ImGuiMouseButton_Left) &&
      !ImGui::IsItemToggledOpen() && actions.selectSceneNode != nullptr) {
    (*actions.selectSceneNode)(nodeIndex);
  }
  if (actions.authorSceneNode && ImGui::BeginPopupContextItem("Node actions")) {
    actions.rowPopup = {sceneGraph.identity(), sceneGraph.nodeIncarnation(nodeIndex), nodeIndex,
                        ImGui::GetCurrentContext()->BeginPopupStack.back().PopupId};
    ImGui::BeginDisabled(linkedReadOnly);
    if (actions.beginInlineRename && ImGui::MenuItem("Rename inline", "F2"))
      (*actions.beginInlineRename)(nodeIndex);
    if (ImGui::MenuItem("Rename..."))
      (*actions.authorSceneNode)(nodeIndex, SceneNodeAuthoringAction::Rename);
    if (ImGui::MenuItem("Add empty child..."))
      (*actions.authorSceneNode)(nodeIndex, SceneNodeAuthoringAction::CreateEmpty);
    if (ImGui::MenuItem("Duplicate subtree..."))
      (*actions.authorSceneNode)(nodeIndex, SceneNodeAuthoringAction::DuplicateSubtree);
    if (ImGui::MenuItem("Delete subtree..."))
      (*actions.authorSceneNode)(nodeIndex, SceneNodeAuthoringAction::DeleteSubtree);
    ImGui::EndDisabled();
    if (actions.canMakeLinkedEditable && *actions.canMakeLinkedEditable &&
        (*actions.canMakeLinkedEditable)(nodeIndex)) {
      ImGui::Separator();
      if (ImGui::MenuItem("Make Editable"))
        (*actions.authorSceneNode)(nodeIndex, SceneNodeAuthoringAction::MakeEditable);
      if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Unlock this linked placement family in one undoable step");
    }
    if (actions.setSceneIsolation) {
      ImGui::Separator();
      const auto isolatedRoot = sceneGraph.isolatedSubtreeRoot();
      const bool canIsolate = !actions.visibilityReadOnly &&
                              isolatedRoot != nodeIndex &&
                              sceneGraph.canIsolateSubtree(nodeIndex);
      if (ImGui::MenuItem("Isolate selection", nullptr, false, canIsolate)) {
        actions.setSceneIsolation(nodeIndex);
      }
      if (actions.visibilityReadOnly) {
        ShowItemTooltip("Deactivate the render setup before isolating a subtree.",
                        ImGuiHoveredFlags_AllowWhenDisabled);
      }
      if (isolatedRoot && ImGui::MenuItem("Exit isolation")) {
        actions.setSceneIsolation(std::nullopt);
      }
    }
    ImGui::EndPopup();
  }
  if (ImGui::IsItemHovered()) {
    ShowItemTooltip(linkedReadOnly ? "Linked asset (read-only)" : (node->name.empty() ? row.label : node->name));
  }
  if (editing && actions.inlineRename->active && actions.inlineRename->node == nodeIndex) {
    auto& edit = *actions.inlineRename;
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::PushID(static_cast<int>(edit.graphIdentity >> 32));
    ImGui::PushID(static_cast<int>(edit.graphIdentity));
    ImGui::PushID(static_cast<int>(edit.session >> 32));
    ImGui::PushID(static_cast<int>(edit.session));
    edit.inputId = ImGui::GetID("##SceneHierarchyRename");
    const bool focusing = std::exchange(edit.focusRequested, false);
    if (focusing) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(std::max(40.0f, ImGui::GetContentRegionAvail().x));
    const bool enter = ImGui::InputText("##SceneHierarchyRename", edit.name.data(), edit.name.size(),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool active = ImGui::IsItemActive();
    if (active) edit.hadFocus = true;
    if (std::exchange(edit.revealRequested, false)) {
      ImGui::SetScrollHereY(0.5f); ImGui::SetScrollHereX(0.25f);
    }
    if (!edit.error.empty() && (active || ImGui::IsItemHovered()))
      ImGui::SetTooltip("%s", edit.error.c_str());
    const bool escape = active && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    const bool abandoned = !active && edit.hadFocus && !enter && !focusing;
    ImGui::PopID(); ImGui::PopID(); ImGui::PopID(); ImGui::PopID();
    if ((escape || abandoned) && actions.cancelInlineRename) (*actions.cancelInlineRename)();
    else if (enter && actions.commitInlineRename) (*actions.commitInlineRename)();
  }
  if (indent > 0.0f)
    ImGui::Unindent(indent);

  ImGui::TableNextColumn();
  const bool localVisible = sceneGraph.previewLocalVisible(nodeIndex);
  bool visible = localVisible;
  ImGui::BeginDisabled(linkedReadOnly || actions.visibilityReadOnly);
  if (ImGui::Checkbox("##SceneHierarchyVisible", &visible) &&
      actions.setSceneNodeVisible != nullptr) {
    (*actions.setSceneNodeVisible)(nodeIndex, visible);
  }
  ImGui::EndDisabled();
  if (actions.visibilityReadOnly) {
    ShowItemTooltip("Deactivate the render setup before editing node visibility.",
                    ImGuiHoveredFlags_AllowWhenDisabled);
  } else {
    ShowItemTooltip(linkedReadOnly ? "Linked asset visibility is read-only"
                                   : "Authored visibility",
                    ImGuiHoveredFlags_AllowWhenDisabled);
  }
  const bool hiddenByParent = localVisible && sceneGraph.isNodeActive(nodeIndex) &&
                              !sceneGraph.isNodeEffectivelyVisibleWithoutIsolation(nodeIndex);
  const bool outsideIsolation = sceneGraph.isolatedSubtreeRoot() &&
                                !sceneGraph.isNodeInIsolatedSubtree(nodeIndex);
  if (hiddenByParent || outsideIsolation) {
    ImGui::SameLine();
    ImGui::TextDisabled("%s", hiddenByParent ? "parent" : "outside");
    ShowItemTooltip(hiddenByParent
        ? (outsideIsolation ? "Hidden by a parent and outside the isolated subtree"
                            : "Hidden by a parent")
        : "Outside the isolated subtree");
  }

  ImGui::TableNextColumn();
  if (ImGui::SmallButton("Focus##SceneHierarchyFocus") &&
      actions.focusSceneNode != nullptr) {
    (*actions.focusSceneNode)(nodeIndex);
  }

  ImGui::TableNextColumn();
  ImGui::BeginDisabled(linkedReadOnly);
  SceneHierarchyParentChange nodeParentChange = DrawSceneHierarchyParentCombo(
      sceneGraph, nodeIndex, *node, actions, candidateCache);
  ImGui::EndDisabled();
  if (!parentChange.requested && nodeParentChange.requested) {
    parentChange = nodeParentChange;
  }

  ImGui::TableNextColumn();
  bool selectable = node->selectable;
  ImGui::BeginDisabled(linkedReadOnly);
  if (ImGui::Checkbox("##SceneHierarchySelectable", &selectable) &&
      actions.setSceneNodeSelectable && *actions.setSceneNodeSelectable)
    (*actions.setSceneNodeSelectable)(nodeIndex, selectable);
  ImGui::EndDisabled();
  if (node->selectable && !sceneGraph.isNodeEffectivelySelectable(nodeIndex))
    ShowItemTooltip("Selection is disabled by a parent");

  ImGui::TableNextColumn();
  bool hoverable = node->hoverable;
  ImGui::BeginDisabled(linkedReadOnly);
  if (ImGui::Checkbox("##SceneHierarchyHoverable", &hoverable) &&
      actions.setSceneNodeHoverable && *actions.setSceneNodeHoverable)
    (*actions.setSceneNodeHoverable)(nodeIndex, hoverable);
  ImGui::EndDisabled();
  if (node->hoverable && !sceneGraph.isNodeEffectivelyHoverable(nodeIndex))
    ShowItemTooltip("Hover is disabled by a parent");

  ImGui::PopID();
  ImGui::PopID();
  ImGui::PopID();
}

void DrawSceneHierarchyPanel(
    const container::scene::SceneGraph &sceneGraph,
    const SceneHierarchyPanelActions &actions,
    SceneHierarchyParentCandidateCacheState &candidateCache,
    SceneHierarchyCache &hierarchyCache, size_t &submittedRows) {
  submittedRows = 0u;
  if (sceneGraph.nodeCount() == 0) {
    hierarchyCache.refresh(sceneGraph);
    candidateCache.popupOpen = false;
    return;
  }
  if (!ImGui::TreeNode("Scene Hierarchy")) {
    if (sceneGraph.isolatedSubtreeRoot()) {
      ImGui::SameLine();
      ImGui::TextDisabled("Isolation active");
    }
    candidateCache.popupOpen = false;
    if (actions.cancelInlineRename) (*actions.cancelInlineRename)();
    return;
  }
  hierarchyCache.refresh(sceneGraph);
  if (actions.beginInlineRename && !ImGui::IsAnyItemActive() &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
      ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
      ImGui::IsKeyPressed(ImGuiKey_F2, false)) {
    (*actions.beginInlineRename)(actions.selectedMeshNode);
    hierarchyCache.refresh(sceneGraph);
  }

  if (actions.authorSceneNode && ImGui::Button("Add empty node")) {
    const auto parent = sceneGraph.getNode(actions.selectedMeshNode)
        ? actions.selectedMeshNode : actions.rootSceneNode;
    (*actions.authorSceneNode)(parent, SceneNodeAuthoringAction::CreateEmpty);
  }
  if (actions.setSceneIsolation) {
    const auto placeBesidePreviousButton = [](const char *label) {
      const auto &style = ImGui::GetStyle();
      const float rightEdge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
      const float buttonWidth = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
      if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + buttonWidth <= rightEdge) {
        ImGui::SameLine();
      }
    };
    const auto isolatedRoot = sceneGraph.isolatedSubtreeRoot();
    if (actions.authorSceneNode) placeBesidePreviousButton("Isolate selection");
    const bool canIsolate = !actions.visibilityReadOnly &&
                            isolatedRoot != actions.selectedMeshNode &&
                            sceneGraph.canIsolateSubtree(actions.selectedMeshNode);
    ImGui::BeginDisabled(!canIsolate);
    if (ImGui::Button("Isolate selection")) {
      actions.setSceneIsolation(actions.selectedMeshNode);
    }
    ImGui::EndDisabled();
    if (actions.visibilityReadOnly) {
      ShowItemTooltip("Deactivate the render setup before isolating a subtree.",
                      ImGuiHoveredFlags_AllowWhenDisabled);
    } else if (!canIsolate && isolatedRoot != actions.selectedMeshNode) {
      ShowItemTooltip("Select an active scene occurrence to isolate its subtree.",
                      ImGuiHoveredFlags_AllowWhenDisabled);
    }
    if (isolatedRoot) {
      placeBesidePreviousButton("Exit isolation");
      if (ImGui::Button("Exit isolation")) {
        actions.setSceneIsolation(std::nullopt);
      }
    }
  }
  if (const auto isolatedRoot = sceneGraph.isolatedSubtreeRoot()) {
    ImGui::TextWrapped("Isolating %s", SceneHierarchyNodeName(sceneGraph, *isolatedRoot).c_str());
  }

  if (ImGui::BeginTable("SceneHierarchyTable", 6,
                        ImGuiTableFlags_BordersInnerV |
                            ImGuiTableFlags_RowBg |
                            ImGuiTableFlags_Resizable |
                            ImGuiTableFlags_SizingStretchProp |
                            ImGuiTableFlags_ScrollY |
                            ImGuiTableFlags_ScrollX,
                        ImVec2(0.0f, 300.0f), 720.0f)) {
    SceneHierarchyParentChange parentChange{};
    ImGui::TableSetupColumn("Node", ImGuiTableColumnFlags_WidthStretch, 0.48f);
    const float visibilityWidth = std::max(
        82.0f, ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x +
                   ImGui::CalcTextSize("outside").x);
    ImGui::TableSetupColumn("Visible", ImGuiTableColumnFlags_WidthFixed,
                            visibilityWidth);
    ImGui::TableSetupColumn("Focus", ImGuiTableColumnFlags_WidthFixed, 72.0f);
    ImGui::TableSetupColumn("Parent", ImGuiTableColumnFlags_WidthStretch,
                            0.32f);
    ImGui::TableSetupColumn("Selectable", ImGuiTableColumnFlags_WidthFixed, 86.0f);
    ImGui::TableSetupColumn("Hoverable", ImGuiTableColumnFlags_WidthFixed, 86.0f);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    const float rowHeight =
        ImGui::GetFrameHeight() + ImGui::GetStyle().CellPadding.y * 2.0f;
    const auto rows = hierarchyCache.rows();
    ImGuiListClipper clipper;
    clipper.Begin(
        static_cast<int>(std::min<size_t>(
            rows.size(), static_cast<size_t>(std::numeric_limits<int>::max()))),
        rowHeight);
    if (actions.inlineRename && actions.inlineRename->active) {
      if (const auto row = hierarchyCache.rowForNode(actions.inlineRename->node);
          row && *row < static_cast<size_t>(std::numeric_limits<int>::max()))
        clipper.IncludeItemByIndex(static_cast<int>(*row));
    }
    if (candidateCache.popupOpen && candidateCache.source == &sceneGraph &&
        candidateCache.identity == sceneGraph.identity()) {
      if (const auto row = hierarchyCache.rowForNode(candidateCache.nodeIndex);
          row && *row < static_cast<size_t>(std::numeric_limits<int>::max()))
        clipper.IncludeItemByIndex(static_cast<int>(*row));
    }
    candidateCache.popupOpen = false;
    while (clipper.Step()) {
      for (int index = clipper.DisplayStart; index < clipper.DisplayEnd;
           ++index) {
        DrawSceneHierarchyRow(sceneGraph, rows[static_cast<size_t>(index)],
                              rowHeight, actions, parentChange, candidateCache,
                              hierarchyCache);
        ++submittedRows;
      }
    }
    ImGui::EndTable();
    if (parentChange.requested && actions.reparentSceneNode != nullptr) {
      (*actions.reparentSceneNode)(parentChange.nodeIndex,
                                   parentChange.parent);
    }
  }
  ImGui::TreePop();
}

bool IsGltfModelFile(const std::filesystem::path &path) {
  const std::string extension =
      ToLowerAscii(container::util::pathToUtf8(path.extension()));
  return extension == ".gltf" || extension == ".glb";
}

bool IsAuxiliaryModelFile(const std::filesystem::path &path) {
  const std::string extension =
      ToLowerAscii(container::util::pathToUtf8(path.extension()));
  return extension == ".usd" || extension == ".usda" || extension == ".usdc" ||
         extension == ".usdz" || extension == ".ifc" || extension == ".ifcx" ||
         extension == ".bim" ||
         (extension == ".vdb" && container::geometry::vdb::IsAvailable());
}

std::optional<std::filesystem::path>
ResolveRelativeAssetPath(std::string_view relativePath) {
  const auto relative =
      container::util::pathFromUtf8(std::string(relativePath));
  const std::array<std::filesystem::path, 2> candidates = {
      container::util::executableDirectory() / relative,
      std::filesystem::current_path() / relative,
  };

  for (const auto &candidate : candidates) {
    std::error_code error;
    if (std::filesystem::is_regular_file(candidate, error)) {
      return candidate;
    }
  }

  return std::nullopt;
}

std::optional<std::filesystem::path>
ResolveRelativeAssetDirectory(std::string_view relativePath) {
  const auto relative =
      container::util::pathFromUtf8(std::string(relativePath));
  const std::array<std::filesystem::path, 2> candidates = {
      container::util::executableDirectory() / relative,
      std::filesystem::current_path() / relative,
  };

  for (const auto &candidate : candidates) {
    std::error_code error;
    if (std::filesystem::is_directory(candidate, error)) {
      return candidate;
    }
  }

  return std::nullopt;
}

std::filesystem::path ComparableModelPath(const std::filesystem::path &input) {
  std::filesystem::path path = input;
  if (path.is_relative()) {
    std::error_code existsError;
    const auto exeRelative =
        container::util::executableDirectory() / std::filesystem::path(path);
    if (std::filesystem::exists(exeRelative, existsError)) {
      path = exeRelative;
    } else {
      std::error_code currentPathError;
      const auto workingDirectory =
          std::filesystem::current_path(currentPathError);
      if (!currentPathError) {
        path = workingDirectory / path;
      }
    }
  }

  std::error_code canonicalError;
  const auto canonical =
      std::filesystem::weakly_canonical(path, canonicalError);
  if (!canonicalError) {
    return canonical.lexically_normal();
  }

  std::error_code absoluteError;
  const auto absolute = std::filesystem::absolute(path, absoluteError);
  if (!absoluteError) {
    return absolute.lexically_normal();
  }

  return path.lexically_normal();
}

bool TextFileContains(const std::filesystem::path &path,
                      std::string_view needle) {
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    return false;
  }

  constexpr size_t kBufferSize = 64u * 1024u;
  std::string carry;
  carry.reserve(needle.size());
  std::array<char, kBufferSize> buffer{};
  while (file) {
    file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const std::streamsize read = file.gcount();
    if (read <= 0) {
      break;
    }

    std::string chunk = carry;
    chunk.append(buffer.data(), static_cast<size_t>(read));
    if (chunk.find(needle) != std::string::npos) {
      return true;
    }

    const size_t carrySize = std::min(needle.size(), chunk.size());
    carry.assign(chunk.end() - static_cast<std::ptrdiff_t>(carrySize),
                 chunk.end());
  }

  return false;
}

bool heuristicRenderableIfc5Layer(const std::filesystem::path &path) {
  const std::filesystem::path dir = path.parent_path();
  const std::string stem = container::util::pathToUtf8(path.stem());
  const std::string lowerStem = ToLowerAscii(stem);
  if (const size_t add = lowerStem.find("-add-");
      add != std::string::npos && add > 0u) {
    const std::filesystem::path candidate =
        dir / container::util::pathFromUtf8(stem.substr(0, add) + ".ifcx");
    std::error_code existsError;
    return std::filesystem::exists(candidate, existsError);
  }

  if ((lowerStem.starts_with("add-") ||
       ToLowerAscii(container::util::pathToUtf8(dir.filename())) ==
           "advanced") &&
      dir.has_parent_path()) {
    std::error_code iterError;
    for (const std::filesystem::directory_entry &entry :
         std::filesystem::directory_iterator(dir.parent_path(), iterError)) {
      if (iterError) {
        break;
      }
      const std::string candidateExtension =
          ToLowerAscii(container::util::pathToUtf8(entry.path().extension()));
      if (!entry.is_regular_file() || candidateExtension != ".ifcx") {
        continue;
      }
      const std::string candidateStem =
          ToLowerAscii(container::util::pathToUtf8(entry.path().stem()));
      if (candidateStem.find("-add-") == std::string::npos &&
          !candidateStem.starts_with("add-")) {
        return true;
      }
    }
  }
  return false;
}

bool HasRenderableAuxiliaryHint(const std::filesystem::path &path) {
  const std::string extension =
      ToLowerAscii(container::util::pathToUtf8(path.extension()));
  if (extension == ".ifcx") {
    return TextFileContains(path, "usd::usdgeom::mesh") ||
           TextFileContains(path, "usd::usdgeom::basiscurves") ||
           TextFileContains(path, "points::array") ||
           TextFileContains(path, "points::base64") ||
           TextFileContains(path, "pcd::base64") ||
           heuristicRenderableIfc5Layer(path);
  }
  if (extension == ".ifc") {
    // The native importer also supports BReps, sweeps, curves and surfaces.
    // Two token hints no longer describe its supported representation families.
    return true;
  }
  return true;
}

std::string AuxiliarySampleLabel(std::string_view prefix,
                                 const std::filesystem::path &root,
                                 const std::filesystem::path &path) {
  std::error_code error;
  std::filesystem::path relative = std::filesystem::relative(path, root, error);
  if (error) {
    relative = path.filename();
  }
  relative.replace_extension();

  std::string relativeLabel = container::util::pathToUtf8(relative);
  for (size_t pos = 0;
       (pos = relativeLabel.find_first_of("/\\", pos)) != std::string::npos;) {
    relativeLabel.replace(pos, 1, " / ");
    pos += 3;
  }

  std::string label(prefix);
  label += " / ";
  label += relativeLabel;
  if (ToLowerAscii(container::util::pathToUtf8(path.extension())) == ".ifc")
    label += " (STEP)";
  return label;
}

std::vector<DiscoveredSampleAsset> DiscoverAuxiliarySampleAssets() {
  std::vector<DiscoveredSampleAsset> assets;
  for (const KnownSampleDirectory &directory :
       kKnownAuxiliarySampleDirectories) {
    const auto root = ResolveRelativeAssetDirectory(directory.relativePath);
    if (!root) {
      continue;
    }

    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(
             *root, std::filesystem::directory_options::skip_permission_denied,
             error),
         end;
         !error && it != end; it.increment(error)) {
      std::error_code fileError;
      if (!it->is_regular_file(fileError) ||
          !IsAuxiliaryModelFile(it->path())) {
        continue;
      }

      if (!HasRenderableAuxiliaryHint(it->path())) {
        continue;
      }

      assets.push_back({
          AuxiliarySampleLabel(directory.labelPrefix, *root, it->path()),
          it->path(),
      });
    }
  }

  std::ranges::sort(assets, {}, &DiscoveredSampleAsset::label);
  return assets;
}

std::string ModelPathKey(const std::filesystem::path &path) {
  std::string key = container::util::pathToUtf8(ComparableModelPath(path));
#ifdef _WIN32
  key = ToLowerAscii(std::move(key));
#endif
  return key;
}

std::optional<std::filesystem::path> ResolveSampleModelsRoot() {
  const std::array<std::filesystem::path, 2> candidates = {
      container::util::executableDirectory() /
          std::filesystem::path(kSampleModelsRelativeRoot),
      std::filesystem::current_path() /
          std::filesystem::path(kSampleModelsRelativeRoot),
  };

  for (const auto &candidate : candidates) {
    std::error_code error;
    if (std::filesystem::is_directory(candidate, error)) {
      return candidate;
    }
  }

  return std::nullopt;
}

std::optional<std::filesystem::path>
FindFirstModelFileInDirectory(const std::filesystem::path &directory) {
  std::error_code error;
  if (!std::filesystem::is_directory(directory, error)) {
    return std::nullopt;
  }

  std::vector<std::filesystem::path> candidates;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end; it.increment(error)) {
    std::error_code fileError;
    if (it->is_regular_file(fileError) && IsGltfModelFile(it->path())) {
      candidates.push_back(it->path());
    }
  }

  if (candidates.empty()) {
    return std::nullopt;
  }

  std::ranges::sort(candidates);
  const auto gltf = std::ranges::find_if(candidates, [](const auto &path) {
    return ToLowerAscii(container::util::pathToUtf8(path.extension())) ==
           ".gltf";
  });
  return gltf != candidates.end() ? *gltf : candidates.front();
}

std::optional<std::filesystem::path>
FindFirstModelFileRecursive(const std::filesystem::path &directory) {
  std::error_code error;
  std::vector<std::filesystem::path> candidates;
  for (std::filesystem::recursive_directory_iterator it(
           directory,
           std::filesystem::directory_options::skip_permission_denied, error),
       end;
       !error && it != end; it.increment(error)) {
    std::error_code fileError;
    if (it->is_regular_file(fileError) && IsGltfModelFile(it->path())) {
      candidates.push_back(it->path());
    }
  }

  if (candidates.empty()) {
    return std::nullopt;
  }

  std::ranges::sort(candidates);
  return candidates.front();
}

std::optional<std::filesystem::path>
PreferredSampleModelPath(const std::filesystem::path &modelDirectory,
                         std::string &selectedVariant) {
  static constexpr std::array<std::string_view, 6> kPreferredVariantFolders = {{
      "glTF",
      "glTF-Binary",
      "glTF-Embedded",
      "glTF-MaterialsCommon",
      "glTF-pbrSpecularGlossiness",
      "glTF-KTX-BasisU",
  }};

  for (std::string_view variant : kPreferredVariantFolders) {
    const auto variantDirectory =
        modelDirectory / std::filesystem::path(variant);
    if (auto path = FindFirstModelFileInDirectory(variantDirectory)) {
      selectedVariant = std::string(variant);
      return path;
    }
  }

  if (auto path = FindFirstModelFileRecursive(modelDirectory)) {
    selectedVariant =
        container::util::pathToUtf8(path->parent_path().filename());
    return path;
  }

  return std::nullopt;
}

std::string ImportScaleLabel(float scale) {
  for (size_t i = 0; i < kImportScaleValues.size(); ++i) {
    if (scale == kImportScaleValues[i]) {
      return kImportScaleLabels[i];
    }
  }
  return std::to_string(scale) + "x";
}

void CheckVkResult(VkResult result) {
  if (result != VK_SUCCESS) {
    throw std::runtime_error("ImGui Vulkan backend error");
  }
}

ImGui_ImplVulkan_PipelineInfo guiPipelineInfo(RenderingPassHandle renderPass) {
  if (!renderPass || renderPass->colorFormats.size() != 1 ||
      renderPass->colorFormats.front() == VK_FORMAT_UNDEFINED) {
    throw std::invalid_argument("ImGui requires a post-process color attachment");
  }
  ImGui_ImplVulkan_PipelineInfo info{};
  info.PipelineRenderingCreateInfo = renderPass->pipelineInfo();
  info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
  return info;
}

constexpr size_t TelemetryPhaseIndex(GuiRendererTelemetryPhase phase) {
  return static_cast<size_t>(phase);
}

float TelemetryPhaseMs(const GuiRendererTelemetrySnapshot &snapshot,
                       GuiRendererTelemetryPhase phase) {
  if (phase == GuiRendererTelemetryPhase::Count) {
    return 0.0f;
  }
  return snapshot.timing.cpuMs[TelemetryPhaseIndex(phase)];
}

constexpr GuiRendererTelemetryPhase
GuiTelemetryPhase(container::renderer::RendererTelemetryPhase phase) {
  switch (phase) {
  case container::renderer::RendererTelemetryPhase::Frame:
    return GuiRendererTelemetryPhase::Frame;
  case container::renderer::RendererTelemetryPhase::WaitForFrame:
    return GuiRendererTelemetryPhase::WaitForFrame;
  case container::renderer::RendererTelemetryPhase::Readbacks:
    return GuiRendererTelemetryPhase::Readbacks;
  case container::renderer::RendererTelemetryPhase::AcquireImage:
    return GuiRendererTelemetryPhase::AcquireImage;
  case container::renderer::RendererTelemetryPhase::ImageFenceWait:
    return GuiRendererTelemetryPhase::ImageFenceWait;
  case container::renderer::RendererTelemetryPhase::ResourceGrowth:
    return GuiRendererTelemetryPhase::ResourceGrowth;
  case container::renderer::RendererTelemetryPhase::Gui:
    return GuiRendererTelemetryPhase::Gui;
  case container::renderer::RendererTelemetryPhase::SceneUpdate:
    return GuiRendererTelemetryPhase::SceneUpdate;
  case container::renderer::RendererTelemetryPhase::DescriptorUpdate:
    return GuiRendererTelemetryPhase::DescriptorUpdate;
  case container::renderer::RendererTelemetryPhase::CommandRecord:
    return GuiRendererTelemetryPhase::CommandRecord;
  case container::renderer::RendererTelemetryPhase::QueueSubmit:
    return GuiRendererTelemetryPhase::QueueSubmit;
  case container::renderer::RendererTelemetryPhase::Screenshot:
    return GuiRendererTelemetryPhase::Screenshot;
  case container::renderer::RendererTelemetryPhase::Present:
    return GuiRendererTelemetryPhase::Present;
  case container::renderer::RendererTelemetryPhase::Count:
    return GuiRendererTelemetryPhase::Count;
  }
  return GuiRendererTelemetryPhase::Count;
}

GuiRendererTelemetryView GuiRendererTelemetry(
    const container::renderer::RendererTelemetryView &telemetry) {
  GuiRendererTelemetryView uiTelemetry{};
  uiTelemetry.summary = {
      .frameCount = telemetry.summary.frameCount,
      .averageCpuFrameMs = telemetry.summary.averageCpuFrameMs,
      .p95CpuFrameMs = telemetry.summary.p95CpuFrameMs,
      .maxCpuFrameMs = telemetry.summary.maxCpuFrameMs,
      .averageGpuKnownMs = telemetry.summary.averageGpuKnownMs,
      .maxGpuKnownMs = telemetry.summary.maxGpuKnownMs};
  uiTelemetry.history.reserve(telemetry.history.size());
  for (const auto &sample : telemetry.history) {
    uiTelemetry.history.push_back({.frameIndex = sample.frameIndex,
                                   .cpuFrameMs = sample.cpuFrameMs,
                                   .gpuKnownMs = sample.gpuKnownMs,
                                   .waitForFrameMs = sample.waitForFrameMs,
                                   .presentMs = sample.presentMs});
  }

  const auto &source = telemetry.latest;
  auto &latest = uiTelemetry.latest;
  latest.valid = source.valid;
  latest.frameIndex = source.frameIndex;
  latest.imageIndex = source.imageIndex;
  for (size_t i = 0; i < container::renderer::kRendererTelemetryPhaseCount;
       ++i) {
    const auto phase =
        static_cast<container::renderer::RendererTelemetryPhase>(i);
    latest.timing.cpuMs[TelemetryPhaseIndex(GuiTelemetryPhase(phase))] =
        source.timing.cpuMs[i];
  }
  latest.timing.gpuKnownMs = source.timing.gpuKnownMs;
  latest.timing.gpuSource =
      std::string(container::renderer::rendererGpuTimingSourceName(
          source.timing.gpuSource));
  latest.culling = {.inputCount = source.culling.inputCount,
                    .frustumPassedCount = source.culling.frustumPassedCount,
                    .occlusionPassedCount =
                        source.culling.occlusionPassedCount};
  latest.lightCulling = {
      .submittedLights = source.lightCulling.submittedLights,
      .activeClusters = source.lightCulling.activeClusters,
      .totalClusters = source.lightCulling.totalClusters,
      .maxLightsPerCluster = source.lightCulling.maxLightsPerCluster,
      .droppedLightReferences = source.lightCulling.droppedLightReferences,
      .clusterCullMs = source.lightCulling.clusterCullMs,
      .clusteredLightingMs = source.lightCulling.clusteredLightingMs};
  latest.workload = {.objectCount = source.workload.objectCount,
                     .opaqueDrawCount = source.workload.opaqueDrawCount,
                     .transparentDrawCount =
                         source.workload.transparentDrawCount,
                     .totalDrawCount = source.workload.totalDrawCount,
                     .submittedLights = source.workload.submittedLights};
  latest.resources = {
      .swapchainWidth = source.resources.swapchainWidth,
      .swapchainHeight = source.resources.swapchainHeight,
      .swapchainImageCount = source.resources.swapchainImageCount,
      .cameraBufferCount = source.resources.cameraBufferCount,
      .objectBufferCapacity = source.resources.objectBufferCapacity,
      .oitNodeCapacity = source.resources.oitNodeCapacity,
      .oitStorageRangeLimited = source.resources.oitStorageRangeLimited,
      .oitPoolOverflowed = source.resources.oitPoolOverflowed,
      .clusteredLightingFallback = source.resources.clusteredLightingFallback};
  if (const auto &presentation = source.resources.presentation) {
    latest.resources.presentation = GuiRendererSwapchainPresentationTelemetry{
        presentation->generation, presentation->format, presentation->colorSpace,
        presentation->presentMode};
  }
  latest.sync = {.frameSlot = source.sync.frameSlot,
                 .maxFramesInFlight = source.sync.maxFramesInFlight,
                 .serializedConcurrency = source.sync.serializedConcurrency,
                 .concurrencyReason = source.sync.concurrencyReason,
                 .swapchainRecreateCount = source.sync.swapchainRecreateCount,
                 .deviceWaitIdleCount = source.sync.deviceWaitIdleCount};
  latest.graph = {.totalPasses = source.graph.totalPasses,
                  .enabledPasses = source.graph.enabledPasses,
                  .activePasses = source.graph.activePasses,
                  .skippedPasses = source.graph.skippedPasses,
                  .cpuTimedPasses = source.graph.cpuTimedPasses,
                  .gpuTimedPasses = source.graph.gpuTimedPasses};
  latest.gpuProfiler = {
      .source = std::string(container::renderer::rendererGpuTimingSourceName(
          source.gpuProfiler.source)),
      .available = source.gpuProfiler.available,
      .resultLatencyFrames = source.gpuProfiler.resultLatencyFrames,
      .status = source.gpuProfiler.status};
  latest.graphicsFramesInFlight = source.graphicsFramesInFlight;
  if (const auto retired = telemetry.latestRetiredGraphics()) {
    uiTelemetry.latestRetiredGraphics = GuiRendererSubmittedGraphicsTiming{
        .frameIndex = retired->frameIndex,
        .resultLatencyFrames = retired->resultLatencyFrames,
        .gpuPassSumMs = retired->gpuPassSumMs,
        .gpuGraphicsMs = retired->gpuGraphicsMs};
  }
  latest.passes.reserve(source.passes.size());
  for (const auto &pass : source.passes) {
    latest.passes.push_back({.name = pass.name,
                             .enabled = pass.enabled,
                             .active = pass.active,
                             .cpuTimed = pass.cpuTimed,
                             .gpuTimed = pass.gpuTimed,
                             .cpuRecordMs = pass.cpuRecordMs,
                             .gpuKnownMs = pass.gpuKnownMs,
                             .status = pass.status,
                             .blocker = pass.blocker});
  }
  return uiTelemetry;
}

float PercentOf(float value, float total) {
  return total > 0.0f ? (value / total) * 100.0f : 0.0f;
}

bool DrawTransformControls(const char *label, TransformControls &transform,
                           bool allowMirroring = true, float dragSpeed = 0.05f,
                           std::optional<uint64_t> *gesture = nullptr,
                           uint64_t *nextGesture = nullptr,
                           bool *gestureActive = nullptr) {
  bool changed = false;
  const auto trackGesture = [&] {
    if (gesture && nextGesture && ImGui::IsItemActivated())
      *gesture = ++*nextGesture;
    if (gestureActive)
      *gestureActive |= ImGui::IsItemActive();
  };
  if (ImGui::TreeNode(label)) {
    changed |= ImGui::DragFloat3("Position", &transform.position.x, dragSpeed);
    trackGesture();
    changed |=
        ImGui::DragFloat3("Rotation", &transform.rotationDegrees.x, 0.5f);
    trackGesture();
    const auto originalScale = transform.scale;
    if (ImGui::DragFloat3("Scale", &transform.scale.x, dragSpeed,
                         allowMirroring ? -1000.0f : 0.001f, 1000.0f)) {
      for (int axis = 0; axis < 3; ++axis)
        if (transform.scale[axis] != originalScale[axis])
          transform.scale[axis] = allowMirroring
              ? clampSignedScale(transform.scale[axis])
              : std::clamp(transform.scale[axis], .001f, 1000.0f);
      changed = true;
    }
    trackGesture();
    ImGui::TreePop();
  }
  return changed;
}

const char *ViewportGestureLabel(ViewportGesture gesture) {
  switch (gesture) {
  case ViewportGesture::None:
    return "Idle";
  case ViewportGesture::FlyLook:
    return "Fly";
  case ViewportGesture::Orbit:
    return "Orbit";
  case ViewportGesture::Pan:
    return "Pan";
  case ViewportGesture::TransformDrag:
    return "Transform";
  case ViewportGesture::MeasurementRegion:
    return "Measurement region";
  }
  return "Idle";
}

bool ToolButton(const char *label, ViewportTool tool, ViewportTool activeTool,
                const char *tooltip = nullptr) {
  if (tool == activeTool) {
    ImGui::PushStyleColor(ImGuiCol_Button,
                          ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
  }
  const bool clicked = ImGui::Button(label);
  if (tool == activeTool) {
    ImGui::PopStyleColor();
  }
  if (tooltip != nullptr) {
    ShowItemTooltip(tooltip);
  }
  return clicked;
}

const char *TransformAxisLabel(TransformAxis axis) {
  switch (axis) {
  case TransformAxis::Free:
    return "Free";
  case TransformAxis::X:
    return "X";
  case TransformAxis::Y:
    return "Y";
  case TransformAxis::Z:
    return "Z";
  }
  return "Free";
}

const char *CameraViewPresetLabel(CameraViewPreset preset) {
  switch (preset) {
  case CameraViewPreset::Front:
    return "Front";
  case CameraViewPreset::Back:
    return "Back";
  case CameraViewPreset::Right:
    return "Right";
  case CameraViewPreset::Left:
    return "Left";
  case CameraViewPreset::Top:
    return "Top";
  case CameraViewPreset::Bottom:
    return "Bottom";
  }
  return "Front";
}

glm::vec3 elevationNormalForPreset(CameraViewPreset preset) {
  switch (preset) {
  case CameraViewPreset::Front:
    return glm::vec3{0.0f, 0.0f, -1.0f};
  case CameraViewPreset::Back:
    return glm::vec3{0.0f, 0.0f, 1.0f};
  case CameraViewPreset::Right:
    return glm::vec3{-1.0f, 0.0f, 0.0f};
  case CameraViewPreset::Left:
    return glm::vec3{1.0f, 0.0f, 0.0f};
  case CameraViewPreset::Top:
    return glm::vec3{0.0f, -1.0f, 0.0f};
  case CameraViewPreset::Bottom:
    return glm::vec3{0.0f, 1.0f, 0.0f};
  }
  return glm::vec3{0.0f, 0.0f, -1.0f};
}

const char *BimElevationTechnicalStyleLabel(BimElevationTechnicalStyle style) {
  switch (style) {
  case BimElevationTechnicalStyle::Shaded:
    return "Shaded";
  case BimElevationTechnicalStyle::ShadedWithLines:
    return "Technical";
  case BimElevationTechnicalStyle::HiddenLine:
    return "Hidden line";
  }
  return "Technical";
}

std::string ViewpointSnapshotDisplayName(const ViewpointSnapshotState &snapshot,
                                         size_t fallbackIndex) {
  if (!snapshot.label.empty()) {
    return snapshot.label;
  }
  return "Viewpoint " + std::to_string(fallbackIndex + 1u);
}

std::string CompactIdentifier(std::string_view value, size_t maxLength = 72u) {
  if (value.size() <= maxLength) {
    return std::string(value);
  }
  if (maxLength <= 3u) {
    return std::string(value.substr(0u, maxLength));
  }
  const size_t prefixLength = (maxLength - 3u) / 2u;
  const size_t suffixLength = maxLength - 3u - prefixLength;
  return std::string(value.substr(0u, prefixLength)) + "..." +
         std::string(value.substr(value.size() - suffixLength));
}

std::string
ViewpointSnapshotSelectionLabel(const ViewpointSnapshotState &snapshot) {
  if (!snapshot.selectedBimGuid.empty()) {
    return snapshot.selectedBimType.empty()
               ? snapshot.selectedBimGuid
               : snapshot.selectedBimType + " [" + snapshot.selectedBimGuid +
                     "]";
  }
  if (!snapshot.selectedBimSourceId.empty()) {
    const std::string sourceId =
        CompactIdentifier(BimDisplayedSourceId(snapshot.selectedBimSourceId));
    return snapshot.selectedBimType.empty()
               ? sourceId
               : snapshot.selectedBimType + " [" + sourceId + "]";
  }
  if (!snapshot.selectedBimType.empty()) {
    return snapshot.selectedBimType;
  }
  if (snapshot.selectedBimObjectIndex != std::numeric_limits<uint32_t>::max()) {
    return "BIM object " + std::to_string(snapshot.selectedBimObjectIndex);
  }
  if (snapshot.selectedMeshNode != std::numeric_limits<uint32_t>::max()) {
    return "Scene node " + std::to_string(snapshot.selectedMeshNode);
  }
  return "None";
}

std::string ViewpointModelPathKey(std::string_view value) {
  if (value.empty()) {
    return {};
  }

  const std::filesystem::path path =
      container::util::pathFromUtf8(std::string(value));
  std::string key = container::util::pathToUtf8(ComparableModelPath(path));
  std::ranges::replace(key, '\\', '/');
#ifdef _WIN32
  key = ToLowerAscii(std::move(key));
#endif
  return key;
}

bool ViewpointSnapshotModelMismatch(const ViewpointSnapshotState &snapshot,
                                    const BimInspectionState &inspection) {
  // The qualified occurrence can survive changes to unrelated source files.
  // The renderer verifies the exact source ID and authored GUID on restore.
  if (inspection.federated &&
      container::geometry::ifc::SplitIfcFederationSourceId(snapshot.selectedBimSourceId))
    return false;
  return viewpointModelMismatch(snapshot, inspection.modelPath,
                                inspection.modelSourceFingerprints);
}

float BimMeasurementExtent(float extent) {
  return std::isfinite(extent) ? std::max(extent, 0.0f) : 0.0f;
}

glm::vec3 BimMeasurementDimensions(const glm::vec3 &size) {
  return {BimMeasurementExtent(size.x), BimMeasurementExtent(size.y),
          BimMeasurementExtent(size.z)};
}

float BimMeasurementFootprintArea(const glm::vec3 &dimensions) {
  return dimensions.x * dimensions.z;
}

float BimMeasurementVolume(const glm::vec3 &dimensions) {
  return dimensions.x * dimensions.y * dimensions.z;
}

constexpr std::array<const char *, 6> kBimMeasurementSnapModeLabels{{
    "Off",
    "Vertex",
    "Edge",
    "Face",
    "Bounds",
    "Floor",
}};

const char *BimMeasurementSnapModeLabel(BimMeasurementSnapMode mode) {
  const auto index = static_cast<size_t>(mode);
  if (index >= kBimMeasurementSnapModeLabels.size()) {
    return kBimMeasurementSnapModeLabels.front();
  }
  return kBimMeasurementSnapModeLabels[index];
}

std::string BimMeasurementSelectionLabel(const BimInspectionState &inspection) {
  if (!inspection.displayName.empty()) {
    return inspection.displayName;
  }

  std::string label = inspection.type.empty() ? "BIM object" : inspection.type;
  label += " ";
  label += std::to_string(inspection.selectedObjectIndex);
  if (!inspection.guid.empty()) {
    label += " [";
    label += CompactIdentifier(inspection.guid, 36u);
    label += "]";
  } else if (!inspection.sourceId.empty()) {
    label += " [";
    label += CompactIdentifier(BimDisplayedSourceId(inspection.sourceId), 36u);
    label += "]";
  }
  return label;
}

std::optional<BimMeasurementCapturedPoint>
captureBimMeasurementPointFromSelection(
    const BimInspectionState &inspection,
    const BimMeasurementSnapUiState &snapState) {
  if (!inspection.hasSelectionBounds) {
    return std::nullopt;
  }

  BimMeasurementCapturedPoint captured{
      .center = inspection.selectionBoundsCenter,
      .objectIndex = inspection.selectedObjectIndex,
      .label = BimMeasurementSelectionLabel(inspection),
      .modelPath = inspection.modelPath,
      .snapKind = container::renderer::BimSnapKind::BoundsCenter,
  };
  if (snapState.mode == BimMeasurementSnapMode::Off) {
    return captured;
  }

  using container::renderer::BimSnapKind;
  static constexpr std::array kVertexKinds{BimSnapKind::BoundsCorner};
  static constexpr std::array kEdgeKinds{BimSnapKind::EdgeMidpoint};
  static constexpr std::array kFaceKinds{BimSnapKind::FaceCenter};
  static constexpr std::array kBoundsKinds{BimSnapKind::BoundsCorner,
                                           BimSnapKind::BoundsCenter};
  static constexpr std::array kFloorKinds{BimSnapKind::FloorElevation};

  std::span<const BimSnapKind> allowedKinds{};
  switch (snapState.mode) {
  case BimMeasurementSnapMode::Vertex:
    allowedKinds = std::span<const BimSnapKind>{kVertexKinds};
    break;
  case BimMeasurementSnapMode::Edge:
    allowedKinds = std::span<const BimSnapKind>{kEdgeKinds};
    break;
  case BimMeasurementSnapMode::Face:
    allowedKinds = std::span<const BimSnapKind>{kFaceKinds};
    break;
  case BimMeasurementSnapMode::Bounds:
    allowedKinds = std::span<const BimSnapKind>{kBoundsKinds};
    break;
  case BimMeasurementSnapMode::Floor:
    allowedKinds = std::span<const BimSnapKind>{kFloorKinds};
    break;
  case BimMeasurementSnapMode::Off:
    return captured;
  }

  const container::renderer::BimBoundsSnapInput snapInput{
      .objectIndex = inspection.selectedObjectIndex,
      .min = inspection.selectionBoundsMin,
      .max = inspection.selectionBoundsMax,
      .floorElevation = inspection.selectionFloorElevation,
      .screenDistancePixels = 0.0f,
      .label = captured.label,
      .includeFloorElevation = true,
  };
  const std::vector<container::renderer::BimSnapCandidate> candidates =
      container::renderer::BuildBimBoundsSnapCandidates(snapInput);
  const std::optional<container::renderer::BimSnapCandidate> best =
      container::renderer::BestBimSnapCandidate(
          candidates, snapState.maxScreenDistancePixels, allowedKinds);
  if (!best.has_value()) {
    return captured;
  }

  captured.center = best->worldPosition;
  captured.objectIndex = best->objectIndex;
  captured.label = best->label.empty() ? captured.label : best->label;
  captured.snapKind = best->kind;
  return captured;
}

void DrawBimCoordinateReadout(
    const container::renderer::BimCoordinateReadout &readout) {
  if (const auto &site = readout.siteCoordinatesMetres) {
    const auto &project = readout.projectCoordinates;
    ImGui::TextWrapped("%s project XYZ (m, +Y up): %.12g, %.12g, %.12g",
        readout.pickedPoint ? "Picked" : "Selection center", project.x, project.y, project.z);
    if (!readout.crsLabel.empty())
      ImGui::TextWrapped("Site CRS: %s", readout.crsLabel.c_str());
    ImGui::TextWrapped("Site easting: %.12g m", site->x);
    ImGui::TextWrapped("Site northing: %.12g m", site->y);
    if (readout.siteHeightVerified) {
      ImGui::TextWrapped("Site height: %.12g m (%s)", site->z, readout.siteVerticalReference.c_str());
    } else if (readout.siteVerticalReference.empty()) {
      ImGui::TextWrapped("Site height unavailable. The vertical reference is unknown.");
    } else {
      ImGui::TextWrapped("Site height unavailable. The source height is unverified in %s.",
          readout.siteVerticalReference.c_str());
    }
    return;
  }
  ImGui::Text("Renderer: %.3f, %.3f, %.3f", readout.rendererWorld.x,
              readout.rendererWorld.y, readout.rendererWorld.z);
  ImGui::Text("Project: %.3f, %.3f, %.3f", readout.projectCoordinates.x,
              readout.projectCoordinates.y, readout.projectCoordinates.z);
  if (readout.hasSurveyCoordinates) {
    ImGui::Text("Survey: %.3f, %.3f, %.3f", readout.surveyCoordinates.x,
                readout.surveyCoordinates.y, readout.surveyCoordinates.z);
  }
  if (!readout.crsLabel.empty()) {
    ImGui::TextWrapped("CRS readout: %s", readout.crsLabel.c_str());
  }
}

void DrawBimScheduleRows(std::string_view tableId,
                         std::span<const container::renderer::BimScheduleRow>
                             rows) {
  if (rows.empty()) {
    ImGui::TextDisabled("No rows");
    return;
  }
  const float line = ImGui::GetTextLineHeightWithSpacing();
  const float height = line * static_cast<float>(std::min<size_t>(rows.size(), 8) + 2);
  if (ImGui::BeginTable(std::string(tableId).c_str(), 5,
                        ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                            ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                            ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit,
                        {0, height})) {
    ImGui::TableSetupColumn("Key", 0, 155);
    ImGui::TableSetupColumn("Storey", 0, 115);
    ImGui::TableSetupColumn("Rows", 0, 60);
    ImGui::TableSetupColumn("Est. box area (u²)", 0, 145);
    ImGui::TableSetupColumn("Est. box vol. (u³)", 0, 145);
    ImGui::TableSetupScrollFreeze(1, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto &row = rows[i];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(row.key.c_str());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(row.storey.empty() ? "-" : row.storey.c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%u", row.count);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", row.estimatedArea);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", row.estimatedVolume);
      }
    }
    ImGui::EndTable();
  }
}

float BimMeasurementElevationAxisAngleDegrees(
    const container::renderer::BimMeasurementResult &measurement) {
  constexpr float kRadiansToDegrees = 57.29577951308232f;
  if (measurement.distance <= 0.0f) {
    return 0.0f;
  }
  return std::acos(std::clamp(std::abs(measurement.elevationDelta) /
                                  measurement.distance,
                              0.0f, 1.0f)) *
         kRadiansToDegrees;
}

ImVec4 BimSemanticLegendColor(container::renderer::BimSemanticColorMode mode,
                              size_t valueIndex) {
  static constexpr std::array<ImVec4, 14> kBimSemanticLegendPalette{{
      {0.16f, 0.47f, 0.86f, 1.0f},
      {0.86f, 0.29f, 0.24f, 1.0f},
      {0.13f, 0.58f, 0.39f, 1.0f},
      {0.88f, 0.58f, 0.16f, 1.0f},
      {0.55f, 0.36f, 0.80f, 1.0f},
      {0.10f, 0.65f, 0.72f, 1.0f},
      {0.82f, 0.33f, 0.58f, 1.0f},
      {0.45f, 0.52f, 0.22f, 1.0f},
      {0.93f, 0.42f, 0.18f, 1.0f},
      {0.22f, 0.62f, 0.93f, 1.0f},
      {0.62f, 0.43f, 0.25f, 1.0f},
      {0.42f, 0.46f, 0.58f, 1.0f},
      {0.70f, 0.28f, 0.42f, 1.0f},
      {0.34f, 0.68f, 0.51f, 1.0f},
  }};

  const uint32_t semanticId = static_cast<uint32_t>(
      std::min<size_t>(valueIndex + 1u, std::numeric_limits<uint32_t>::max()));
  const uint32_t paletteIndex =
      (semanticId - 1u + static_cast<uint32_t>(mode) * 3u) %
      static_cast<uint32_t>(kBimSemanticLegendPalette.size());
  return kBimSemanticLegendPalette[paletteIndex];
}

std::span<const std::string>
BimSemanticLegendValues(container::renderer::BimSemanticColorMode mode,
                        const BimInspectionState &inspection) {
  switch (mode) {
  case container::renderer::BimSemanticColorMode::Type:
    return inspection.elementTypes;
  case container::renderer::BimSemanticColorMode::Storey:
    return inspection.elementStoreys;
  case container::renderer::BimSemanticColorMode::Material:
    return inspection.elementMaterials;
  case container::renderer::BimSemanticColorMode::FireRating:
    return inspection.elementFireRatings;
  case container::renderer::BimSemanticColorMode::LoadBearing:
    return inspection.elementLoadBearingValues;
  case container::renderer::BimSemanticColorMode::Status:
    return inspection.elementStatuses;
  case container::renderer::BimSemanticColorMode::Off:
    break;
  }
  return {};
}

std::string
BimSemanticSelectionValue(container::renderer::BimSemanticColorMode mode,
                          const BimInspectionState &inspection) {
  switch (mode) {
  case container::renderer::BimSemanticColorMode::Type:
    return inspection.type;
  case container::renderer::BimSemanticColorMode::Storey:
    return !inspection.storeyName.empty() ? inspection.storeyName
                                          : inspection.storeyId;
  case container::renderer::BimSemanticColorMode::Material:
    return !inspection.materialName.empty() ? inspection.materialName
                                            : inspection.materialCategory;
  case container::renderer::BimSemanticColorMode::FireRating:
    return inspection.fireRating;
  case container::renderer::BimSemanticColorMode::LoadBearing:
    return inspection.loadBearing;
  case container::renderer::BimSemanticColorMode::Status:
    return inspection.status;
  case container::renderer::BimSemanticColorMode::Off:
    break;
  }
  return {};
}

std::optional<size_t> FindStringIndex(std::span<const std::string> values,
                                      const std::string &value) {
  if (value.empty()) {
    return std::nullopt;
  }
  const auto it = std::ranges::find(values, value);
  if (it == values.end()) {
    return std::nullopt;
  }
  return static_cast<size_t>(std::distance(values.begin(), it));
}

bool ContainsCaseInsensitive(std::string_view haystack,
                             std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  return ToLowerAscii(std::string(haystack))
             .find(ToLowerAscii(std::string(needle))) != std::string::npos;
}

const char *
BimDisciplinePresetLabel(container::renderer::BimDisciplinePreset preset) {
  switch (preset) {
  case container::renderer::BimDisciplinePreset::None:
    return "No preset";
  case container::renderer::BimDisciplinePreset::Architecture:
    return "Architecture";
  case container::renderer::BimDisciplinePreset::MepXray:
    return "MEP x-ray";
  }
  return "No preset";
}

bool PropertyMatchesSearch(
    const container::renderer::BimElementProperty &property,
    std::string_view search) {
  return ContainsCaseInsensitive(property.set, search) ||
         ContainsCaseInsensitive(property.name, search) ||
         ContainsCaseInsensitive(property.value, search) ||
         ContainsCaseInsensitive(property.category, search);
}

void DrawRelationshipNodeLabel(
    const container::renderer::BimRelationshipNode &node) {
  if (!node.label.empty()) {
    ImGui::TextWrapped("%s", node.label.c_str());
  } else if (!node.guid.empty()) {
    ImGui::TextWrapped("%s", node.guid.c_str());
  } else if (!node.sourceId.empty()) {
    ImGui::TextWrapped("%s", node.sourceId.c_str());
  } else if (node.objectIndex != std::numeric_limits<uint32_t>::max()) {
    ImGui::TextWrapped("Object %u", node.objectIndex);
  } else {
    ImGui::TextWrapped("(unnamed)");
  }
}

void DrawBimBrowserPageControls(const char *id, BimBrowserPage &page,
                               size_t rowCount) {
  page.clamp(rowCount);
  ImGui::PushID(id);
  if (rowCount == 0u) {
    ImGui::TextDisabled("0 entries");
  } else {
    ImGui::TextDisabled("Entries %zu..%zu of %zu", page.begin(rowCount) + 1u,
                        page.end(rowCount), rowCount);
  }
  const size_t pageCount = BimBrowserPage::count(rowCount);
  if (pageCount > 1u) {
    ImGui::BeginDisabled(page.index() == 0u);
    if (ImGui::SmallButton("First")) {
      page.set(0u, rowCount);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Previous")) {
      page.set(page.index() - 1u, rowCount);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(page.index() + 1u == pageCount);
    if (ImGui::SmallButton("Next")) {
      page.set(page.index() + 1u, rowCount);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Last")) {
      page.set(pageCount - 1u, rowCount);
    }
    ImGui::EndDisabled();
    ImGui::SetNextItemWidth(100.0f);
    const bool submitted = ImGui::InputScalar(
        "Page", ImGuiDataType_U64, &page.requestedPage(), nullptr, nullptr,
        "%llu", ImGuiInputTextFlags_EnterReturnsTrue);
    if (submitted || ImGui::IsItemDeactivatedAfterEdit()) {
      page.applyRequestedPage(rowCount);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("of %zu (100 entries per page)", pageCount);
  }
  ImGui::PopID();
}

void DrawSemanticLegendEntry(container::renderer::BimSemanticColorMode mode,
                             size_t valueIndex, const std::string &label) {
  ImGui::PushID(static_cast<int>(valueIndex));
  const ImVec4 color = BimSemanticLegendColor(mode, valueIndex);
  ImGui::ColorButton("##SemanticLegendSwatch", color,
                     ImGuiColorEditFlags_NoTooltip |
                         ImGuiColorEditFlags_NoDragDrop,
                     ImVec2(16.0f, 16.0f));
  ImGui::SameLine();
  ImGui::TextWrapped("%s", label.c_str());
  ImGui::PopID();
}

} // namespace

bool viewpointModelMismatch(
    const ViewpointSnapshotState &snapshot, std::string_view currentPath,
    std::span<const container::util::ContentFingerprint> currentFingerprints) {
  if (!snapshot.bimModelSourceFingerprints.empty()) {
    return !std::ranges::equal(snapshot.bimModelSourceFingerprints, currentFingerprints);
  }
  return !snapshot.bimModelPath.empty() &&
         ViewpointModelPathKey(snapshot.bimModelPath) != ViewpointModelPathKey(currentPath);
}

void detail::drawBimGraphSpatialEdges(
    const renderer::BimRelationshipGraph &graph,
    BimRelationshipBrowserCache &cache) {
  const auto nodes = graph.nodes();
  const auto edges = graph.edges();
  const auto spatialEdges = cache.spatialEdgeIndices();
  auto &page = cache.spatialEdgesPage;
  DrawBimBrowserPageControls("BimSpatialEdgesPage", page, spatialEdges.size());
  // A clipped table has no active scroll child to receive the reset.
  if (!ImGui::BeginTable(
          "BimGraphSpatialEdges", 3,
          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
              ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY |
              ImGuiTableFlags_ScrollX,
          ImVec2(0.0f, 180.0f), 900.0f)) {
    return;
  }
  if (page.takeScrollReset()) {
    ImGui::SetScrollY(0.0f);
  }
  ImGui::TableSetupColumn("Parent");
  ImGui::TableSetupColumn("Child");
  ImGui::TableSetupColumn("Label");
  ImGui::TableSetupScrollFreeze(0, 1);
  ImGui::TableHeadersRow();
  const size_t end = page.end(spatialEdges.size());
  for (size_t i = page.begin(spatialEdges.size()); i < end; ++i) {
    const auto &edge = edges[spatialEdges[i]];
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    DrawRelationshipNodeLabel(nodes[edge.from]);
    ImGui::TableNextColumn();
    DrawRelationshipNodeLabel(nodes[edge.to]);
    ImGui::TableNextColumn();
    ImGui::TextWrapped("%s", edge.label.c_str());
  }
  ImGui::EndTable();
}

namespace {
using MaterialProperty = container::geometry::gltf::GltfMaterialProperty;
using MaterialExtension = container::geometry::gltf::GltfMaterialExtension;
using MaterialPhase = container::material::MaterialEditGesturePhase;
using MaterialPatch = container::geometry::gltf::GltfMaterialPatch;
constexpr std::array<const char*,size_t(MaterialProperty::Count)> kMaterialPropertyLabels{
    "Base color", "Metallic", "Roughness", "Emissive color", "Alpha cutoff", "Normal scale", "Occlusion strength",
    "Emissive strength", "Index of refraction", "Dispersion", "Transmission", "Thickness", "Attenuation distance", "Attenuation color",
    "Clearcoat", "Clearcoat roughness", "Clearcoat normal scale", "Sheen color", "Sheen roughness",
    "Specular", "Specular color", "Iridescence", "Iridescence index of refraction", "Iridescence minimum thickness",
    "Iridescence maximum thickness", "Anisotropy", "Anisotropy rotation (radians)", "Diffuse transmission",
    "Diffuse transmission color", "Diffuse color (specular/glossiness)", "Specular color (specular/glossiness)", "Glossiness"};
constexpr std::array<const char*,size_t(MaterialExtension::Count)> kMaterialExtensionLabels{
    "Unlit", "Emissive strength", "Index of refraction", "Dispersion", "Transmission", "Volume", "Clearcoat", "Sheen",
    "Specular", "Iridescence", "Anisotropy", "Diffuse transmission", "Specular/glossiness"};
bool sameMaterialBinding(const MaterialInspectorTarget& a,const MaterialInspectorTarget& b) {
  auto x=a,y=b;x.authoredRevision=y.authoredRevision=0;return x==y;
}
void validateMaterialTarget(const MaterialInspectorTarget& target) {
  if(!target.graphIdentity || !target.assetIdentity || target.selectedGraphNode==UINT32_MAX ||
      target.bindingGraphNode==UINT32_MAX || target.runtimeMaterial==UINT32_MAX || target.sourceMaterial<0)
    throw std::invalid_argument("Choose an editable material binding first");
}
void validateMaterialBindingTarget(const MaterialInspectorTarget& target) {
  if(!target.graphIdentity || !target.assetIdentity || target.selectedGraphNode==UINT32_MAX ||
      target.bindingGraphNode==UINT32_MAX || target.runtimeMaterial==UINT32_MAX || target.sourceMaterial< -1)
    throw std::invalid_argument("Choose an active material surface first");
}
void validateMaterialCatalogTarget(const MaterialCatalogTarget& target) {
  if(!target.graphIdentity || !target.assetIdentity || target.runtimeMaterial==UINT32_MAX || target.sourceMaterial< -1)
    throw std::invalid_argument("Choose an active material from the catalog first");
}
bool unitMaterialProperty(MaterialProperty property) {
  switch(property) {
  case MaterialProperty::BaseColor:case MaterialProperty::Metallic:case MaterialProperty::Roughness:
  case MaterialProperty::Emissive:case MaterialProperty::OcclusionStrength:case MaterialProperty::Transmission:
  case MaterialProperty::AttenuationColor:case MaterialProperty::Clearcoat:case MaterialProperty::ClearcoatRoughness:
  case MaterialProperty::SheenColor:case MaterialProperty::SheenRoughness:case MaterialProperty::Specular:
  case MaterialProperty::SpecularColor:case MaterialProperty::Iridescence:case MaterialProperty::Anisotropy:
  case MaterialProperty::DiffuseTransmission:case MaterialProperty::DiffuseTransmissionColor:
  case MaterialProperty::SpecularGlossinessDiffuse:case MaterialProperty::SpecularGlossinessSpecular:
  case MaterialProperty::Glossiness:return true;
  default:return false;
  }
}
void validateMaterialNumber(MaterialProperty property,double value,bool schemaDefault=false) {
  if(schemaDefault && property==MaterialProperty::AttenuationDistance && value==std::numeric_limits<double>::infinity()) return;
  if(!std::isfinite(value) || std::abs(value)>std::numeric_limits<float>::max())
    throw std::invalid_argument("Material values must be finite and representable by the renderer");
  if(unitMaterialProperty(property) && (value<0 || value>1)) throw std::invalid_argument("This material value must be between zero and one");
  if(property==MaterialProperty::Ior && value!=0 && value<1) throw std::invalid_argument("Index of refraction must be zero or at least one");
  if(property==MaterialProperty::IridescenceIor && value<1) throw std::invalid_argument("Iridescence index of refraction must be at least one");
  if(property==MaterialProperty::AttenuationDistance && (value<=0 || float(value)<=0)) throw std::invalid_argument("Attenuation distance must be positive");
  if((property==MaterialProperty::AlphaCutoff || property==MaterialProperty::EmissiveStrength || property==MaterialProperty::Dispersion ||
      property==MaterialProperty::Thickness || property==MaterialProperty::IridescenceThicknessMinimum ||
      property==MaterialProperty::IridescenceThicknessMaximum) && value<0) throw std::invalid_argument("This material value cannot be negative");
}
std::array<double,4> materialDefaults(MaterialProperty property,uint8_t components) {
  std::array<double,4> result{};
  if(components>1) {
    if(property!=MaterialProperty::Emissive && property!=MaterialProperty::SheenColor)
      std::fill_n(result.begin(),components,1.);
  } else switch(property) {
    case MaterialProperty::Metallic:case MaterialProperty::Roughness:case MaterialProperty::NormalScale:
    case MaterialProperty::OcclusionStrength:case MaterialProperty::EmissiveStrength:case MaterialProperty::ClearcoatNormalScale:
    case MaterialProperty::Specular:case MaterialProperty::Glossiness:result[0]=1;break;
    case MaterialProperty::AlphaCutoff:result[0]=.5;break;
    case MaterialProperty::Ior:result[0]=1.5;break;
    case MaterialProperty::IridescenceIor:result[0]=1.3;break;
    case MaterialProperty::IridescenceThicknessMinimum:result[0]=100;break;
    case MaterialProperty::IridescenceThicknessMaximum:result[0]=400;break;
    case MaterialProperty::AttenuationDistance:result[0]=std::numeric_limits<double>::infinity();break;
    default:break;
  }
  return result;
}
std::array<double,4> readMaterialInspectorValue(const tinygltf::Material& source,
    const container::geometry::gltf::GltfMaterialPropertyInfo& info,bool& present) {
  auto result=materialDefaults(info.property,info.components);present=true;
  const auto vector=[&](const std::vector<double>& value) {
    if(value.size()!=info.components) throw std::invalid_argument("Material color has an invalid component count");
    std::copy(value.begin(),value.end(),result.begin());
  };
  switch(info.property) {
    case MaterialProperty::BaseColor:vector(source.pbrMetallicRoughness.baseColorFactor);break;
    case MaterialProperty::Metallic:result[0]=source.pbrMetallicRoughness.metallicFactor;break;
    case MaterialProperty::Roughness:result[0]=source.pbrMetallicRoughness.roughnessFactor;break;
    case MaterialProperty::Emissive:vector(source.emissiveFactor);break;
    case MaterialProperty::AlphaCutoff:result[0]=source.alphaCutoff;break;
    case MaterialProperty::NormalScale:result[0]=source.normalTexture.scale;present=source.normalTexture.index>=0;break;
    case MaterialProperty::OcclusionStrength:result[0]=source.occlusionTexture.strength;present=source.occlusionTexture.index>=0;break;
    default: {
      const auto extension=source.extensions.find(std::string(container::geometry::gltf::GltfMaterialExtensionName(*info.extension)));
      const tinygltf::Value* parent=extension==source.extensions.end()?nullptr:&extension->second;
      if(parent && !parent->IsObject()) throw std::invalid_argument("Material extension is not an object");
      if(parent && info.property==MaterialProperty::ClearcoatNormalScale) {
        parent=parent->Has("clearcoatNormalTexture")?&parent->Get("clearcoatNormalTexture"):nullptr;
        if(parent && !parent->IsObject()) throw std::invalid_argument("Clearcoat normal texture is not an object");
      }
      const std::string leaf(info.path.substr(info.path.rfind('/')+1));
      present=parent && parent->Has(leaf);
      if(present) {
        const auto& value=parent->Get(leaf);
        if(info.components==1) {
          if(!value.IsNumber()) throw std::invalid_argument("Material factor is not numeric");result[0]=value.GetNumberAsDouble();
        } else {
          if(!value.IsArray() || value.ArrayLen()!=info.components) throw std::invalid_argument("Material color has an invalid component count");
          for(size_t i=0;i<info.components;++i) {
            if(!value.Get(int(i)).IsNumber()) throw std::invalid_argument("Material color is not numeric");
            result[i]=value.Get(int(i)).GetNumberAsDouble();
          }
        }
      }
    }
  }
  for(size_t i=0;i<info.components;++i) validateMaterialNumber(info.property,result[i],!present);
  return result;
}
container::geometry::gltf::GltfMaterialNumericValue materialNumericValue(
    const std::array<double,4>& value,uint8_t count) {
  if(count==1) return value[0];
  if(count==3) return std::array<double,3>{value[0],value[1],value[2]};
  return value;
}
void validateMaterialPatch(const MaterialPatch& patch,MaterialPhase phase) {
  using namespace container::geometry::gltf;
  if(!patch.textures.empty()) throw std::invalid_argument("Use a texture transaction to edit texture slots");
  const auto registry=GltfMaterialPropertyRegistry();
  if(patch.values.size()>registry.size() || patch.extensions.size()>size_t(MaterialExtension::Count))
    throw std::invalid_argument("Material patch has too many operations");
  const size_t operations=patch.values.size()+patch.extensions.size()+size_t(patch.alphaMode.has_value())+
      size_t(patch.doubleSided.has_value())+size_t(patch.name.has_value());
  if((phase==MaterialPhase::Cancel && operations) ||
      (phase!=MaterialPhase::Cancel && phase!=MaterialPhase::End && !operations))
    throw std::invalid_argument("Material gesture has an invalid patch");
  std::array<bool,size_t(MaterialProperty::Count)> seen{};
  std::array<bool,size_t(MaterialExtension::Count)> extensions{},disabled{};
  for(const auto& edit:patch.values) {
    const auto index=size_t(edit.property);
    if(index>=seen.size() || seen[index]) throw std::invalid_argument("Material property is invalid or repeated");seen[index]=true;
    std::visit([&](const auto& value) {
      using T=std::decay_t<decltype(value)>;
      if constexpr(!std::is_same_v<T,std::monostate>) {
        if constexpr(std::is_same_v<T,double>) {
          if(registry[index].components!=1) throw std::invalid_argument("Material color requires all components");
          validateMaterialNumber(edit.property,value);
        } else {
          if(value.size()!=registry[index].components) throw std::invalid_argument("Material value has the wrong component count");
          for(const auto component:value) validateMaterialNumber(edit.property,component);
        }
      }
    },edit.value);
  }
  for(const auto& edit:patch.extensions) {
    const auto index=size_t(edit.extension);
    if(index>=extensions.size() || extensions[index]) throw std::invalid_argument("Material feature is invalid or repeated");
    extensions[index]=true;disabled[index]=!edit.enabled;
  }
  for(const auto& edit:patch.values)
    if(const auto feature=registry[size_t(edit.property)].extension;feature && disabled[size_t(*feature)])
      throw std::invalid_argument("A disabled feature cannot receive a numeric edit");
  if(patch.alphaMode && *patch.alphaMode!=GltfMaterialAlphaMode::Opaque && *patch.alphaMode!=GltfMaterialAlphaMode::Mask &&
      *patch.alphaMode!=GltfMaterialAlphaMode::Blend) throw std::invalid_argument("Material alpha mode is invalid");
  if(patch.name) container::scene::ValidateSceneNodeName(*patch.name);
}
void validateMaterialSnapshot(const MaterialInspectorSnapshot& snapshot) {
  if(snapshot.name.size()>4096 || snapshot.error.size()>4096 || snapshot.choices.size()>65536 ||
      snapshot.bindingOperationsError.size()>4096 || snapshot.assignmentChoices.size()>65536 ||
      snapshot.textureEditingError.size()>4096 || snapshot.textureChoices.size()>65536 ||
      snapshot.editBlockedReason.size()>4096 || snapshot.editError.size()>4096 ||
      snapshot.catalogChoices.size()>65536 || snapshot.materialRetirementReason.size()>4096 || snapshot.materialCatalogError.size()>4096)
    throw std::invalid_argument("Material inspector metadata exceeds its limits");
  size_t bytes=0;
  for(const auto& choice:snapshot.choices) {
    if(choice.graphNode==UINT32_MAX || choice.runtimeMaterial==UINT32_MAX || choice.sourceMaterial< -1 || choice.label.size()>256)
      throw std::invalid_argument("Material binding choice is invalid");
    bytes+=sizeof(choice)+choice.label.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("Material binding choices exceed their storage limit");
  }
  std::vector<std::pair<int32_t,uint32_t>> assignmentIds;
  assignmentIds.reserve(snapshot.assignmentChoices.size());
  for(const auto& choice:snapshot.assignmentChoices) {
    if(choice.runtimeMaterial==UINT32_MAX || choice.sourceMaterial< -1 || choice.label.size()>256)
      throw std::invalid_argument("Material assignment choice is invalid");
    bytes+=sizeof(choice)+choice.label.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("Material binding choices exceed their storage limit");
    assignmentIds.emplace_back(choice.sourceMaterial,choice.runtimeMaterial);
  }
  std::ranges::sort(assignmentIds,{},&std::pair<int32_t,uint32_t>::second);
  for(size_t i=1;i<assignmentIds.size();++i)
    if(assignmentIds[i-1].second==assignmentIds[i].second)
      throw std::invalid_argument("Material assignment runtime identities are ambiguous");
  std::ranges::sort(assignmentIds);
  for(size_t i=1;i<assignmentIds.size();++i)
    if(assignmentIds[i].first>=0 && assignmentIds[i-1].first==assignmentIds[i].first)
      throw std::invalid_argument("Material assignment source identities are ambiguous");
  assignmentIds.clear();assignmentIds.reserve(snapshot.catalogChoices.size());
  bool selectedCatalog=false;
  for(const auto& choice:snapshot.catalogChoices) {
    if(choice.runtimeMaterial==UINT32_MAX || choice.sourceMaterial< -1 || choice.label.size()>256)
      throw std::invalid_argument("Material catalog choice is invalid");
    bytes+=sizeof(choice)+choice.label.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("Material catalog exceeds its storage limit");
    assignmentIds.emplace_back(choice.sourceMaterial,choice.runtimeMaterial);
    selectedCatalog=selectedCatalog || (choice.runtimeMaterial==snapshot.catalogTarget.runtimeMaterial && choice.sourceMaterial==snapshot.catalogTarget.sourceMaterial);
  }
  std::ranges::sort(assignmentIds,{},&std::pair<int32_t,uint32_t>::second);
  for(size_t i=1;i<assignmentIds.size();++i) if(assignmentIds[i-1].second==assignmentIds[i].second)
    throw std::invalid_argument("Material catalog runtime identities are ambiguous");
  std::ranges::sort(assignmentIds);
  for(size_t i=1;i<assignmentIds.size();++i) if(assignmentIds[i].first>=0 && assignmentIds[i-1].first==assignmentIds[i].first)
    throw std::invalid_argument("Material catalog source identities are ambiguous");
  if(!snapshot.catalogChoices.empty()) {
    validateMaterialCatalogTarget(snapshot.catalogTarget);
    if(!selectedCatalog) throw std::invalid_argument("The selected catalog material is unavailable");
  }
  if(snapshot.materialRetirementAvailable && (snapshot.catalogChoices.empty() || !snapshot.materialRetirementReason.empty()))
    throw std::invalid_argument("Material retirement needs a proved catalog choice");
  std::vector<uint32_t> textureIds;textureIds.reserve(snapshot.textureChoices.size());
  for(const auto& choice:snapshot.textureChoices) {
    if(choice.sourceTexture>uint32_t(INT32_MAX) || choice.evaluatedTexture< -1 ||
        choice.label.size()>256 || choice.file.size()>65536)
      throw std::invalid_argument("Material texture choice is invalid");
    bytes+=sizeof(choice)+choice.label.size()+choice.file.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("Material texture choices exceed their storage limit");
    textureIds.push_back(choice.sourceTexture);
  }
  std::ranges::sort(textureIds);
  if(std::adjacent_find(textureIds.begin(),textureIds.end())!=textureIds.end())
    throw std::invalid_argument("Material texture source identities are ambiguous");
  for(size_t index=0;index<snapshot.textureSlots.size();++index) {
    const auto& slot=snapshot.textureSlots[index];
    if(slot.label.size()>256 || slot.file.size()>65536 || slot.error.size()>4096 || slot.sourceField.size()>256 ||
        slot.authoredTexture< -1 || slot.evaluatedTexture< -1 || slot.texCoord>1 || slot.channel>4 ||
        (slot.bound && (slot.authoredTexture<0 || slot.evaluatedTexture<0)) ||
        (slot.coupledSlot && size_t(*slot.coupledSlot)>=snapshot.textureSlots.size()))
      throw std::invalid_argument("Material texture slot snapshot is invalid");
    bytes+=sizeof(slot)+slot.label.size()+slot.file.size()+slot.error.size()+slot.sourceField.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("Material texture snapshot exceeds its storage limit");
    container::material::ValidateMaterialTextureSampler(slot.sampler);
    const auto finite=[](double value) {return std::isfinite(value) && std::abs(value)<=std::numeric_limits<float>::max();};
    if(!finite(slot.rotation) || !std::ranges::all_of(slot.offset,finite) || !std::ranges::all_of(slot.scale,finite))
      throw std::invalid_argument("Material texture mapping snapshot is invalid");
    if(slot.coupledSlot) {
      using Slot=container::geometry::gltf::GltfMaterialTextureSlot;
      const auto current=Slot(index),coupled=*slot.coupledSlot;
      if(!((current==Slot::Roughness && coupled==Slot::SpecularColor) ||
          (current==Slot::SpecularColor && coupled==Slot::Roughness)) || !slot.srgb)
        throw std::invalid_argument("Shared specular/glossiness texture requires its color role");
      if(slot.bound) {
        const auto& other=snapshot.textureSlots[size_t(coupled)];
        if(!other.bound || other.coupledSlot!=current || !other.srgb ||
            slot.authoredTexture!=other.authoredTexture || slot.evaluatedTexture!=other.evaluatedTexture ||
            slot.texCoord!=other.texCoord || slot.channel!=other.channel || slot.offset!=other.offset ||
            slot.scale!=other.scale || slot.rotation!=other.rotation || slot.sampler!=other.sampler || slot.sourceField!=other.sourceField)
          throw std::invalid_argument("Shared specular/glossiness texture snapshots disagree");
      }
    }
  }
  if(snapshot.textureEditingAvailable && (!snapshot.available || !snapshot.resourceRevision))
    throw std::invalid_argument("Texture editing requires an editable material and resource catalog revision");
  if(snapshot.bindingOperationsAvailable) validateMaterialBindingTarget(snapshot.target);
  if(snapshot.makeUniqueAvailable && (!snapshot.bindingOperationsAvailable || (snapshot.target.sourceMaterial>=0 && !snapshot.available)))
    throw std::invalid_argument("Material duplication requires an available binding operation");
  if(!snapshot.available) return;
  validateMaterialTarget(snapshot.target);
  if(snapshot.alphaMode!=container::geometry::gltf::GltfMaterialAlphaMode::Opaque &&
      snapshot.alphaMode!=container::geometry::gltf::GltfMaterialAlphaMode::Mask &&
      snapshot.alphaMode!=container::geometry::gltf::GltfMaterialAlphaMode::Blend)
    throw std::invalid_argument("Material inspector alpha mode is invalid");
  for(const auto& info:container::geometry::gltf::GltfMaterialPropertyRegistry()) {
    const auto& value=snapshot.numeric[size_t(info.property)];
    if(value.components!=info.components) throw std::invalid_argument("Material inspector component count is invalid");
    for(size_t i=0;i<info.components;++i) {
      validateMaterialNumber(info.property,value.authored[i],true);validateMaterialNumber(info.property,value.evaluated[i],true);
    }
  }
}
} // namespace

MaterialInspectorSnapshot BuildMaterialInspectorSnapshot(MaterialInspectorTarget target,
    const tinygltf::Material& authored,const tinygltf::Material& evaluated,uint32_t sharedUsers,
    std::span<const MaterialBindingChoice> choices,std::span<const bool> animatedProperties,
    std::span<const bool> animatedExtensions) {
  validateMaterialTarget(target);
  if((!animatedProperties.empty() && animatedProperties.size()!=size_t(MaterialProperty::Count)) ||
      (!animatedExtensions.empty() && animatedExtensions.size()!=size_t(MaterialExtension::Count)) ||
      authored.name.size()>4096 || choices.size()>65536) throw std::invalid_argument("Material inspector input exceeds its limits");
  MaterialInspectorSnapshot result;result.target=target;result.available=true;result.sharedUsers=sharedUsers;
  result.name=authored.name;result.doubleSided=authored.doubleSided;
  if(authored.alphaMode!="OPAQUE" && authored.alphaMode!="MASK" && authored.alphaMode!="BLEND")
    throw std::invalid_argument("Material alpha mode is invalid");
  result.alphaMode=authored.alphaMode=="MASK"?container::geometry::gltf::GltfMaterialAlphaMode::Mask:
      authored.alphaMode=="BLEND"?container::geometry::gltf::GltfMaterialAlphaMode::Blend:container::geometry::gltf::GltfMaterialAlphaMode::Opaque;
  for(const auto& info:container::geometry::gltf::GltfMaterialPropertyRegistry()) {
    auto& number=result.numeric[size_t(info.property)];number.components=info.components;
    number.defaults=materialDefaults(info.property,info.components);
    number.authored=readMaterialInspectorValue(authored,info,number.present);
    bool ignored{};number.evaluated=readMaterialInspectorValue(evaluated,info,ignored);
    number.animated=!animatedProperties.empty() && animatedProperties[size_t(info.property)];
  }
  for(size_t i=0;i<result.extensions.size();++i) {
    result.extensions[i]=authored.extensions.contains(std::string(container::geometry::gltf::GltfMaterialExtensionName(MaterialExtension(i))));
    result.animatedExtensions[i]=!animatedExtensions.empty() && animatedExtensions[i];
  }
  for(const auto& info:container::geometry::gltf::GltfMaterialTextureSlotRegistry()) {
    const auto a=container::geometry::gltf::ReadGltfMaterialTextureBinding(authored,info.slot);
    const auto e=container::geometry::gltf::ReadGltfMaterialTextureBinding(evaluated,info.slot);
    auto& slot=result.textureSlots[size_t(info.slot)];
    slot.label=info.label;slot.srgb=info.srgb || a.coupledSlot.has_value();slot.authoredTexture=a.index;slot.evaluatedTexture=e.index;
    slot.bound=a.index>=0 && e.index>=0;slot.texCoord=a.texCoord;slot.channel=a.channel;
    slot.offset=a.offset;slot.scale=a.scale;slot.rotation=a.rotation;slot.channelEditable=a.channelEditable;
    slot.coupledSlot=a.coupledSlot;slot.sourceField=a.path;
  }
  size_t bytes=0;
  for(const auto& choice:choices) {
    if(choice.label.size()>256) throw std::invalid_argument("Material binding label is too long");
    bytes+=sizeof(choice)+choice.label.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("Material binding choices exceed their storage limit");
  }
  result.choices.assign(choices.begin(),choices.end());validateMaterialSnapshot(result);return result;
}

void GuiManager::queueMaterialEditRequest(QueuedMaterialEdit queued) {
  validateMaterialTarget(queued.target);
  if(!materialInspector_.available || queued.target!=materialInspector_.target ||
      queued.request.sourceMaterial!=queued.target.sourceMaterial)
    throw std::invalid_argument("This material selection has changed; refresh it before editing");
  if (!materialInspector_.editBlockedReason.empty() && queued.request.phase != MaterialPhase::Cancel)
    throw std::invalid_argument(materialInspector_.editBlockedReason);
  const auto& patch=queued.request.patch;
  const bool emptyPatch=patch.values.empty() && patch.extensions.empty() && !patch.alphaMode && !patch.doubleSided && !patch.name && patch.textures.empty();
  if(resourceCatalogActionPending() && (queued.request.phase!=MaterialPhase::End || !emptyPatch))
    throw std::invalid_argument("Wait for the queued resource action before editing factors");
  if((materialTextureEditRequest_ || materialRetirementRequest_) && queued.request.phase!=MaterialPhase::End && queued.request.phase!=MaterialPhase::Cancel)
    throw std::invalid_argument("Wait for the queued texture transaction before editing factors");
  const auto& request=queued.request;
  if(request.phase!=MaterialPhase::Commit && request.phase!=MaterialPhase::Begin && request.phase!=MaterialPhase::Update &&
      request.phase!=MaterialPhase::End && request.phase!=MaterialPhase::Cancel) throw std::invalid_argument("Material gesture phase is invalid");
  if((request.phase==MaterialPhase::Commit)==request.gestureId.has_value() ||
      (request.gestureId && (*request.gestureId==0 || *request.gestureId>((uint64_t(1)<<53)-1))))
    throw std::invalid_argument("Material gesture identity is invalid");
  validateMaterialPatch(request.patch,request.phase);
  if(materialEditRequests_.size()>=64) throw std::invalid_argument("Consume the queued material edits before adding more");
  materialEditRequests_.push_back(std::move(queued));
}

std::vector<QueuedMaterialEdit> GuiManager::consumeMaterialEditRequests() {
  return std::exchange(materialEditRequests_,{});
}

void GuiManager::finishMaterialInspectorGesture(bool cancel) {
  const auto property = std::exchange(materialDraftProperty_, std::nullopt);
  const auto gesture = std::exchange(materialGesture_, 0);
  if (!property) return;
  const auto& number = materialInspector_.numeric[size_t(*property)];
  if (!gesture && (cancel || materialNumericDraft_ == number.authored)) return;

  container::material::GltfMaterialEditRequest request;
  request.sourceMaterial = materialInspector_.target.sourceMaterial;
  if (gesture) {
    request.gestureId = gesture;
    request.phase = cancel ? MaterialPhase::Cancel : MaterialPhase::End;
  }
  if (!cancel)
    request.patch.values.push_back({*property, materialNumericValue(materialNumericDraft_, number.components)});
  try {
    queueMaterialEditRequest({materialInspector_.target, std::move(request)});
  } catch (const std::invalid_argument&) {
    // A typed value can lie outside the material domain. Discard it and
    // restore any renderer preview from earlier in the same interaction.
    if (gesture && !cancel) {
      container::material::GltfMaterialEditRequest restore;
      restore.sourceMaterial = materialInspector_.target.sourceMaterial;
      restore.gestureId = gesture;
      restore.phase = MaterialPhase::Cancel;
      queueMaterialEditRequest({materialInspector_.target, std::move(restore)});
    }
    throw;
  }
}

void GuiManager::setMaterialInspectorSnapshot(MaterialInspectorSnapshot snapshot) {
  validateMaterialSnapshot(snapshot);
  const bool changedBinding=!sameMaterialBinding(materialInspector_.target,snapshot.target);
  if(!snapshot.available || changedBinding || !snapshot.editBlockedReason.empty()) {
    finishMaterialInspectorGesture(true);
    materialNameActive_=false;materialNameEdited_=false;materialInspectorError_.clear();
  }
  if(changedBinding || (materialAssignmentDraft_ && !std::ranges::any_of(snapshot.assignmentChoices,[&](const auto& choice) {
      return *materialAssignmentDraft_==std::pair{choice.sourceMaterial,choice.runtimeMaterial};
    }))) materialAssignmentDraft_.reset();
  if(changedBinding) materialTextureDrafts_={};
  if(!materialNameActive_) {
    materialNameDraft_.fill('\0');std::copy(snapshot.name.begin(),snapshot.name.end(),materialNameDraft_.begin());
  }
  materialInspector_=std::move(snapshot);
}

void GuiManager::queueMaterialBindingSelectionRequest(uint32_t graphNode) {
  if(materialBindingOperationRequest_ || materialTextureEditRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || resourceCatalogActionPending())
    throw std::invalid_argument("Wait for the queued material binding action before changing the inspected surface");
  if(!materialInspector_.target.graphIdentity || !materialInspector_.target.assetIdentity ||
      std::ranges::find(materialInspector_.choices,graphNode,&MaterialBindingChoice::graphNode)==materialInspector_.choices.end())
    throw std::invalid_argument("The selected material binding is no longer available");
  finishMaterialInspectorGesture(true);
  materialBindingSelectionRequest_=MaterialBindingSelectionRequest{materialInspector_.target,graphNode};
}

std::optional<MaterialBindingSelectionRequest> GuiManager::consumeMaterialBindingSelectionRequest() {
  return std::exchange(materialBindingSelectionRequest_,std::nullopt);
}

void GuiManager::queueMaterialBindingOperationRequest(MaterialBindingOperationRequest request) {
  validateMaterialBindingTarget(request.target);
  if(!materialInspector_.bindingOperationsAvailable || request.target!=materialInspector_.target)
    throw std::invalid_argument("This material surface has changed; refresh it before assigning a material");
  if(materialBindingOperationRequest_ || materialBindingSelectionRequest_ || materialTextureEditRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || resourceCatalogActionPending())
    throw std::invalid_argument("Consume the queued material binding action before adding another");
  switch(request.operation) {
  case MaterialBindingOperation::Assign:
    if(request.name || !std::ranges::any_of(materialInspector_.assignmentChoices,[&](const auto& choice) {
        return choice.sourceMaterial==request.sourceMaterial && choice.runtimeMaterial==request.runtimeMaterial;
      })) throw std::invalid_argument("Choose an existing material from the current assignment catalog");
    if(request.runtimeMaterial==request.target.runtimeMaterial)
      throw std::invalid_argument("This surface already uses the selected material");
    break;
  case MaterialBindingOperation::MakeUnique:
    if(!materialInspector_.makeUniqueAvailable || (request.target.sourceMaterial>=0 && !materialInspector_.available) ||
        request.sourceMaterial!=request.target.sourceMaterial || request.runtimeMaterial!=request.target.runtimeMaterial)
      throw std::invalid_argument("This material cannot be duplicated until its source provenance is available");
    if(request.name) container::scene::ValidateSceneNodeName(*request.name);
    break;
  default:throw std::invalid_argument("Material binding operation is invalid");
  }
  // Do not finish/cancel a live factor gesture here. The renderer must prepare
  // every successor first so a failed allocation keeps the old preview/history.
  materialBindingOperationRequest_=std::move(request);
}

std::optional<MaterialBindingOperationRequest> GuiManager::consumeMaterialBindingOperationRequest() {
  return std::exchange(materialBindingOperationRequest_,std::nullopt);
}

void GuiManager::queueMaterialTextureEditRequest(QueuedMaterialTextureEdit queued) {
  using Operation=container::material::MaterialTextureEditOperation;
  validateMaterialTarget(queued.target);
  container::material::ValidateMaterialTextureEditRequest(queued.request);
  if(!materialInspector_.textureEditingAvailable || queued.target!=materialInspector_.target ||
      queued.request.sourceMaterial!=queued.target.sourceMaterial ||
      queued.request.expectedResourceRevision!=materialInspector_.resourceRevision)
    throw std::invalid_argument("This texture catalog or material selection has changed; refresh it before editing");
  if(materialTextureEditRequest_ || materialBindingOperationRequest_ || materialBindingSelectionRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || resourceCatalogActionPending())
    throw std::invalid_argument("Consume the queued material action before editing a texture");
  const auto& slot=materialInspector_.textureSlots[size_t(queued.request.slot)];
  if(!slot.available) throw std::invalid_argument(slot.error.empty()?"This texture slot is not editable":slot.error);
  if((queued.request.operation==Operation::Clear || queued.request.operation==Operation::EditMapping ||
      queued.request.operation==Operation::EditSampler) && !slot.bound)
    throw std::invalid_argument("Choose a bound texture before editing its settings");
  if(!container::material::MaterialTextureMappingEmpty(queued.request.mapping) && !slot.mappingEditable)
    throw std::invalid_argument("Texture mapping is not editable for this surface");
  if(queued.request.sampler && !slot.samplerEditable)
    throw std::invalid_argument("Texture sampler editing is not available for this slot");
  if(queued.request.mapping.channel && !slot.channelEditable)
    throw std::invalid_argument("This texture uses schema-defined channels");
  if(queued.request.operation==Operation::BindExisting) {
    const auto choice=std::ranges::find(materialInspector_.textureChoices,*queued.request.sourceTexture,&MaterialTextureChoice::sourceTexture);
    if(choice==materialInspector_.textureChoices.end() || !(slot.srgb?choice->colorAvailable:choice->dataAvailable))
      throw std::invalid_argument("Choose a texture with the required color/data role from the current catalog");
  }
  // The renderer stages the complete successor before ending an existing
  // factor gesture; a rejected import must leave its preview/history intact.
  materialTextureEditRequest_=std::move(queued);
}

std::optional<QueuedMaterialTextureEdit> GuiManager::consumeMaterialTextureEditRequest() {
  return std::exchange(materialTextureEditRequest_,std::nullopt);
}

void GuiManager::queueMaterialCatalogSelectionRequest(MaterialCatalogSelectionRequest request) {
  validateMaterialCatalogTarget(request.target);
  if(request.target!=materialInspector_.catalogTarget || !std::ranges::any_of(materialInspector_.catalogChoices,[&](const auto& choice) {
      return choice.sourceMaterial==request.sourceMaterial && choice.runtimeMaterial==request.runtimeMaterial;
    })) throw std::invalid_argument("The material catalog changed; refresh it before choosing a material");
  if(materialTextureEditRequest_ || materialBindingOperationRequest_ || materialBindingSelectionRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || resourceCatalogActionPending())
    throw std::invalid_argument("Consume the queued material action before changing the catalog selection");
  materialCatalogSelectionRequest_=std::move(request);
}
std::optional<MaterialCatalogSelectionRequest> GuiManager::consumeMaterialCatalogSelectionRequest() {
  return std::exchange(materialCatalogSelectionRequest_,std::nullopt);
}
void GuiManager::queueMaterialRetirementRequest(MaterialRetirementRequest request) {
  validateMaterialCatalogTarget(request.target);
  if(request.target!=materialInspector_.catalogTarget || !materialInspector_.materialRetirementAvailable ||
      !std::ranges::any_of(materialInspector_.catalogChoices,[&](const auto& choice) {
        return choice.sourceMaterial==request.target.sourceMaterial && choice.runtimeMaterial==request.target.runtimeMaterial;
      })) throw std::invalid_argument("This material cannot be deleted until its catalog selection is refreshed");
  if(materialTextureEditRequest_ || materialBindingOperationRequest_ || materialBindingSelectionRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || resourceCatalogActionPending())
    throw std::invalid_argument("Consume the queued material action before deleting a material");
  materialRetirementRequest_=std::move(request);
}
std::optional<MaterialRetirementRequest> GuiManager::consumeMaterialRetirementRequest() {
  return std::exchange(materialRetirementRequest_,std::nullopt);
}

namespace {
void validateResourceCatalogTarget(const ResourceCatalogTarget& target) {
  using D=ResourceCatalogDomain;using K=ResourceCatalogKind;
  if(!target.assetIdentity || !target.resourceRevision || !target.domainIdentity || !target.incarnation || target.row>=1'000'000 ||
      (target.domain!=D::Archive && target.domain!=D::Evaluated && target.domain!=D::Runtime) ||
      (target.kind!=K::Image && target.kind!=K::Texture && target.kind!=K::Sampler && target.kind!=K::RuntimeTexture) ||
      ((target.domain==D::Runtime)!=(target.kind==K::RuntimeTexture)))
    throw std::invalid_argument("The resource catalog target is invalid");
}
}

void GuiManager::setResourceCatalogSnapshot(ResourceCatalogSnapshot snapshot) {
  if(snapshot.choices.size()>65536 || snapshot.retirementReason.size()>4096 || snapshot.error.size()>4096 ||
      (snapshot.available && (!snapshot.assetIdentity || !snapshot.resourceRevision)) ||
      (!snapshot.available && (!snapshot.choices.empty() || snapshot.selected || snapshot.retirementAvailable)))
    throw std::invalid_argument("The resource catalog snapshot is invalid or exceeds its limits");
  size_t bytes=0;
  std::vector<std::array<uint64_t,3>> keys;keys.reserve(snapshot.choices.size());
  for(const auto& choice:snapshot.choices) {
    validateResourceCatalogTarget(choice.target);
    if(choice.target.assetIdentity!=snapshot.assetIdentity || choice.target.resourceRevision!=snapshot.resourceRevision ||
        choice.label.size()>256)
      throw std::invalid_argument("The resource choice does not belong to this catalog");
    bytes+=sizeof(choice)+choice.label.size();
    if(bytes>16*1024*1024) throw std::invalid_argument("The resource catalog exceeds its storage limit");
    keys.push_back({uint64_t(choice.target.domain),uint64_t(choice.target.kind),choice.target.row});
  }
  std::ranges::sort(keys);
  if(std::adjacent_find(keys.begin(),keys.end())!=keys.end())
    throw std::invalid_argument("The resource catalog contains duplicate rows");
  if(snapshot.selected && !std::ranges::any_of(snapshot.choices,[&](const auto& choice) {return choice.target==*snapshot.selected;}))
    throw std::invalid_argument("The selected resource is absent from the catalog");
  if(snapshot.retirementAvailable && (!snapshot.selected || !snapshot.retirementReason.empty()))
    throw std::invalid_argument("Resource deletion requires a selected resource without blockers");
  if(resourceCatalog_.selected!=snapshot.selected || resourceCatalog_.resourceRevision!=snapshot.resourceRevision ||
      resourceCatalog_.assetIdentity!=snapshot.assetIdentity) resourceCatalogUiError_.clear();
  resourceCatalog_=std::move(snapshot);
}

void GuiManager::queueResourceCatalogSelectionRequest(ResourceCatalogSelectionRequest request) {
  validateResourceCatalogTarget(request.target);
  if(!resourceCatalog_.available || !std::ranges::any_of(resourceCatalog_.choices,[&](const auto& choice) {return choice.target==request.target;}))
    throw std::invalid_argument("The resource catalog changed; refresh it before choosing a resource");
  if(resourceCatalogActionPending() || materialTextureEditRequest_ || materialBindingOperationRequest_ ||
      materialBindingSelectionRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || !materialEditRequests_.empty() || materialDraftProperty_)
    throw std::invalid_argument("Wait for the queued editor action before choosing a resource");
  resourceCatalogSelectionRequest_=std::move(request);
}
std::optional<ResourceCatalogSelectionRequest> GuiManager::consumeResourceCatalogSelectionRequest() {
  return std::exchange(resourceCatalogSelectionRequest_,std::nullopt);
}
void GuiManager::queueResourceRetirementRequest(ResourceRetirementRequest request) {
  validateResourceCatalogTarget(request.target);
  if(!resourceCatalog_.available || !resourceCatalog_.retirementAvailable || resourceCatalog_.selected!=request.target)
    throw std::invalid_argument("This resource cannot be deleted until its catalog selection is refreshed");
  if(resourceCatalogActionPending() || materialTextureEditRequest_ || materialBindingOperationRequest_ ||
      materialBindingSelectionRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || !materialEditRequests_.empty() || materialDraftProperty_)
    throw std::invalid_argument("Wait for the queued editor action before deleting a resource");
  resourceRetirementRequest_=std::move(request);
}
std::optional<ResourceRetirementRequest> GuiManager::consumeResourceRetirementRequest() {
  return std::exchange(resourceRetirementRequest_,std::nullopt);
}

void GuiManager::drawResourceCatalog(std::span<const tinygltf::Image> gltfArchiveImages) {
  const auto& snapshot=resourceCatalog_;
  if(!snapshot.available && snapshot.error.empty()) return;
  ImGui::PushID("ResourceCatalog");ImGui::SeparatorText("Resources");
  const auto selected=std::ranges::find_if(snapshot.choices,[&](const auto& choice) {return snapshot.selected==choice.target;});
  const bool pending=resourceCatalogActionPending() || materialTextureEditRequest_ || materialBindingOperationRequest_ ||
      materialBindingSelectionRequest_ || materialCatalogSelectionRequest_ || materialRetirementRequest_ || !materialEditRequests_.empty() || materialDraftProperty_;
  const auto report=[&](auto&& action) {
    try {action();resourceCatalogUiError_.clear();} catch(const std::exception& error) {resourceCatalogUiError_=error.what();}
  };
  ImGui::BeginDisabled(!snapshot.available || pending);
  if(ImGui::BeginCombo("Resource catalog",selected==snapshot.choices.end()?"Choose a resource":selected->label.c_str())) {
    ImGuiListClipper clipper;clipper.Begin(int(snapshot.choices.size()));
    while(clipper.Step()) for(int row=clipper.DisplayStart;row<clipper.DisplayEnd;++row) {
      const auto& choice=snapshot.choices[size_t(row)];ImGui::PushID(row);
      if(ImGui::Selectable(choice.label.c_str(),snapshot.selected==choice.target))
        report([&] {queueResourceCatalogSelectionRequest({choice.target});});
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  ImGui::BeginDisabled(!snapshot.retirementAvailable);
  if(ImGui::Button("Delete unused resource")) report([&] {queueResourceRetirementRequest({*snapshot.selected});});
  ImGui::EndDisabled();ImGui::EndDisabled();
  if(!snapshot.retirementReason.empty()) ImGui::TextWrapped("%s",snapshot.retirementReason.c_str());
  if(!snapshot.error.empty()) ImGui::TextWrapped("%s",snapshot.error.c_str());
  if(!resourceCatalogUiError_.empty()) ImGui::TextWrapped("%s",resourceCatalogUiError_.c_str());
  ImGui::TextDisabled("Deletion is undoable. Shared resources stay available while in use.");
  gltfXmpInspector_->drawImage(snapshot.selected, gltfArchiveImages);
  ImGui::PopID();
}

void GuiManager::drawMaterialInspector(std::span<const tinygltf::Image> gltfArchiveImages) {
  const auto& snapshot=materialInspector_;
  ImGui::PushID("MaterialInspector");
  const std::array<uint64_t,6> ids{snapshot.target.graphIdentity,snapshot.target.assetIdentity,
      snapshot.target.selectedGraphNode,snapshot.target.bindingGraphNode,snapshot.target.runtimeMaterial,uint64_t(snapshot.target.sourceMaterial)};
  ImGui::PushID(int(ImHashData(ids.data(),sizeof(ids))));
  const auto report=[&](auto&& action) {
    try {action();materialInspectorError_.clear();} catch(const std::exception& error) {materialInspectorError_=error.what();}
  };
  const auto commit=[&](MaterialPatch patch) {
    finishMaterialInspectorGesture(false);
    container::material::GltfMaterialEditRequest request;request.sourceMaterial=snapshot.target.sourceMaterial;request.patch=std::move(patch);
    queueMaterialEditRequest({snapshot.target,std::move(request)});
  };
  const bool cancelNumeric = materialDraftProperty_ &&
      ImGui::IsKeyPressed(ImGuiKey_Escape, ImGuiInputFlags_None, ImGui::GetActiveID());
  if(cancelNumeric) {
    report([&] {finishMaterialInspectorGesture(true);});ImGui::ClearActiveID();
  }
  if(materialDraftProperty_ && ImGui::GetActiveID()==0 && ImGui::GetCurrentContext()->ActiveIdPreviousFrame==0)
    report([&] {finishMaterialInspectorGesture(false);});
  const bool factorsBlocked = !snapshot.editBlockedReason.empty();
  const auto setLabeledWidth = [](const char* label) {
    const float textWidth = ImGui::CalcTextSize(label).x;
    ImGui::SetNextItemWidth(std::max(1.0f, ImGui::GetContentRegionAvail().x - textWidth -
        ImGui::GetStyle().ItemInnerSpacing.x));
  };
  ImGui::SeparatorText("Material");
  const auto drawCatalog = [&] {
    if (snapshot.catalogChoices.empty()) {
      if (!snapshot.materialCatalogError.empty()) ImGui::TextWrapped("%s", snapshot.materialCatalogError.c_str());
      return;
    }
    ImGui::BeginDisabled(materialTextureEditRequest_.has_value() || materialBindingOperationRequest_.has_value() ||
        materialBindingSelectionRequest_.has_value() || materialCatalogSelectionRequest_.has_value() || materialRetirementRequest_.has_value() || resourceCatalogActionPending());
    const auto selected=std::ranges::find(snapshot.catalogChoices,snapshot.catalogTarget.runtimeMaterial,&MaterialAssignmentChoice::runtimeMaterial);
    setLabeledWidth("Material catalog");
    if(ImGui::BeginCombo("Material catalog",selected==snapshot.catalogChoices.end()?"Choose a material":selected->label.c_str())) {
      ImGuiListClipper clipper;clipper.Begin(int(snapshot.catalogChoices.size()));
      while(clipper.Step()) for(int row=clipper.DisplayStart;row<clipper.DisplayEnd;++row) {
        const auto& choice=snapshot.catalogChoices[size_t(row)];ImGui::PushID(int(choice.runtimeMaterial));
        if(ImGui::Selectable(choice.label.c_str(),choice.runtimeMaterial==snapshot.catalogTarget.runtimeMaterial))
          report([&] {queueMaterialCatalogSelectionRequest({snapshot.catalogTarget,choice.sourceMaterial,choice.runtimeMaterial});});
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    ImGui::BeginDisabled(!snapshot.materialRetirementAvailable || materialCatalogSelectionRequest_.has_value());
    if(ImGui::Button("Delete unused material")) report([&] {queueMaterialRetirementRequest({snapshot.catalogTarget});});
    ImGui::EndDisabled();ImGui::EndDisabled();
    if(!snapshot.materialRetirementReason.empty()) ImGui::TextWrapped("%s",snapshot.materialRetirementReason.c_str());
    if(!snapshot.materialCatalogError.empty()) ImGui::TextWrapped("%s",snapshot.materialCatalogError.c_str());
    ShowItemTooltip("Catalog selection leaves surface assignments as they are. Deleted materials can be restored with Undo.");
    gltfXmpInspector_->drawCatalogMaterial(snapshot.catalogTarget.sourceMaterial);
  };
  if(!snapshot.choices.empty()) {
    const auto selected=std::ranges::find(snapshot.choices,snapshot.target.bindingGraphNode,&MaterialBindingChoice::graphNode);
    const auto* label=selected==snapshot.choices.end()?"Choose a surface":selected->label.c_str();
    ImGui::BeginDisabled(materialBindingOperationRequest_.has_value() || materialTextureEditRequest_.has_value() || materialRetirementRequest_.has_value() || materialCatalogSelectionRequest_.has_value() || resourceCatalogActionPending());
    setLabeledWidth("Surface");
    if(ImGui::BeginCombo("Surface",label)) {
      ImGuiListClipper clipper;clipper.Begin(int(snapshot.choices.size()));
      while(clipper.Step()) for(int row=clipper.DisplayStart;row<clipper.DisplayEnd;++row) {
        const auto& choice=snapshot.choices[size_t(row)];ImGui::PushID(int(choice.graphNode));
        if(ImGui::Selectable(choice.label.c_str(),choice.graphNode==snapshot.target.bindingGraphNode))
          report([&] {queueMaterialBindingSelectionRequest(choice.graphNode);});
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    ImGui::EndDisabled();
  }
  const auto drawAssignment = [&] {
    gltfXmpInspector_->drawSurfaceMaterial(snapshot.target.sourceMaterial);
    const bool bindingDisabled=!snapshot.bindingOperationsAvailable || materialBindingOperationRequest_.has_value() ||
      materialBindingSelectionRequest_.has_value() || materialTextureEditRequest_.has_value() || materialRetirementRequest_.has_value() || materialCatalogSelectionRequest_.has_value() || resourceCatalogActionPending();
    ImGui::BeginDisabled(bindingDisabled);
    const auto destination=std::ranges::find_if(snapshot.assignmentChoices,[&](const auto& choice) {
      return materialAssignmentDraft_ && *materialAssignmentDraft_==std::pair{choice.sourceMaterial,choice.runtimeMaterial};
    });
    setLabeledWidth("Assign material");
    if(ImGui::BeginCombo("Assign material",destination==snapshot.assignmentChoices.end()?"Choose a material":destination->label.c_str())) {
      ImGuiListClipper clipper;clipper.Begin(int(snapshot.assignmentChoices.size()));
      while(clipper.Step()) for(int row=clipper.DisplayStart;row<clipper.DisplayEnd;++row) {
        const auto& choice=snapshot.assignmentChoices[size_t(row)];ImGui::PushID(int(choice.runtimeMaterial));
        if(ImGui::Selectable(choice.label.c_str(),destination!=snapshot.assignmentChoices.end() &&
            destination->runtimeMaterial==choice.runtimeMaterial))
          materialAssignmentDraft_=std::pair{choice.sourceMaterial,choice.runtimeMaterial};
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    ImGui::BeginDisabled(!materialAssignmentDraft_ || materialAssignmentDraft_->second==snapshot.target.runtimeMaterial);
    if(ImGui::Button("Assign")) report([&] {
      queueMaterialBindingOperationRequest({snapshot.target,MaterialBindingOperation::Assign,
          materialAssignmentDraft_->first,materialAssignmentDraft_->second,{}});
    });
    ImGui::EndDisabled();ImGui::SameLine();
    ImGui::BeginDisabled(!snapshot.makeUniqueAvailable);
    if(ImGui::Button("Make unique")) report([&] {
      queueMaterialBindingOperationRequest({snapshot.target,MaterialBindingOperation::MakeUnique,
          snapshot.target.sourceMaterial,snapshot.target.runtimeMaterial,{}});
    });
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if(!snapshot.bindingOperationsError.empty()) ImGui::TextWrapped("%s",snapshot.bindingOperationsError.c_str());
  };
  const auto drawLibraries = [&] {
    if ((!snapshot.catalogChoices.empty() || !snapshot.materialCatalogError.empty()) &&
        ImGui::CollapsingHeader("Material library", snapshot.available ? 0 : ImGuiTreeNodeFlags_DefaultOpen))
      drawCatalog();
    ImGui::PopID();
    ImGui::PopID();
    if ((resourceCatalog_.available || !resourceCatalog_.error.empty()) &&
        ImGui::CollapsingHeader("Resource library", snapshot.available ? 0 : ImGuiTreeNodeFlags_DefaultOpen))
      drawResourceCatalog(gltfArchiveImages);
  };
  if(!snapshot.available) {
    ImGui::TextDisabled("Select a surface with an editable material.");
    if(!snapshot.error.empty()) ImGui::TextWrapped("%s",snapshot.error.c_str());
    if(!materialInspectorError_.empty()) ImGui::TextWrapped("%s",materialInspectorError_.c_str());
    if (snapshot.bindingOperationsAvailable || !snapshot.bindingOperationsError.empty()) drawAssignment();
    drawLibraries();
    return;
  }
  if (snapshot.sharedUsers > 1) ImGui::TextDisabled("Shared by %u surfaces", snapshot.sharedUsers);
  if (factorsBlocked) ImGui::TextWrapped("%s", snapshot.editBlockedReason.c_str());
  if (!snapshot.editError.empty()) ImGui::TextWrapped("%s", snapshot.editError.c_str());
  if (!materialInspectorError_.empty()) ImGui::TextWrapped("%s", materialInspectorError_.c_str());
  ImGui::BeginDisabled(factorsBlocked);
  setLabeledWidth("Name");
  const bool nameEscape=materialNameActive_ && ImGui::IsKeyPressed(ImGuiKey_Escape,false);
  const bool nameEnter=ImGui::InputText("Name",materialNameDraft_.data(),materialNameDraft_.size(),ImGuiInputTextFlags_EnterReturnsTrue);
  if(ImGui::IsItemActivated()) {materialNameActive_=true;materialNameEdited_=false;}
  materialNameEdited_=materialNameEdited_ || ImGui::IsItemEdited();
  if(nameEscape) {
    materialNameDraft_.fill('\0');std::copy(snapshot.name.begin(),snapshot.name.end(),materialNameDraft_.begin());
    materialNameActive_=false;materialNameEdited_=false;ImGui::ClearActiveID();
  }
  else if(nameEnter || (materialNameActive_ && ImGui::IsItemDeactivated())) {
    if(materialNameEdited_ && std::string_view(materialNameDraft_.data())!=snapshot.name)
      report([&] {MaterialPatch patch;patch.name=materialNameDraft_.data();commit(std::move(patch));});
    materialNameActive_=false;materialNameEdited_=false;
  }
  ImGui::EndDisabled();

  using TextureSlot = container::geometry::gltf::GltfMaterialTextureSlot;
  const auto missingTexture = [&](MaterialProperty property) -> const char* {
    TextureSlot slot;
    const char* message;
    switch (property) {
    case MaterialProperty::NormalScale:
      slot = TextureSlot::Normal; message = "Bind a normal map in Texture slots"; break;
    case MaterialProperty::OcclusionStrength:
      slot = TextureSlot::Occlusion; message = "Bind an occlusion map in Texture slots"; break;
    case MaterialProperty::ClearcoatNormalScale:
      slot = TextureSlot::ClearcoatNormal; message = "Bind a clearcoat normal map in Texture slots"; break;
    default: return nullptr;
    }
    return snapshot.textureSlots[size_t(slot)].bound ? nullptr : message;
  };
  bool draftDrawn = false;
  const auto drawFactor = [&](MaterialProperty property) {
    const auto index = size_t(property);
    const auto& number = snapshot.numeric[index];
    const char* label = kMaterialPropertyLabels[index];
    const auto* dependency = missingTexture(property);
    const bool color = number.components > 1;
    const auto& style = ImGui::GetStyle();
    const float font = ImGui::GetFontSize();
    const float resetWidth = ImGui::CalcTextSize("Reset").x + 2.f * style.FramePadding.x;
    const float rowWidth = ImGui::GetContentRegionAvail().x;
    const float labelColumn = std::max(10.f * font, ImGui::CalcTextSize(label).x + style.ItemSpacing.x);
    const float minimumEditorWidth = (color ? float(number.components) * 3.6f : 8.f) * font;
    const bool inlineLabel = rowWidth >= labelColumn + minimumEditorWidth + resetWidth + style.ItemSpacing.x;
    ImGui::PushID(int(index));
    if (inlineLabel) {
      const float start = ImGui::GetCursorPosX();
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted(label);
      ImGui::SameLine(start + labelColumn);
    } else {
      ImGui::TextWrapped("%s", label);
    }
    ImGui::BeginDisabled(factorsBlocked || dependency != nullptr);
    auto value = materialDraftProperty_ == property ? materialNumericDraft_ : number.authored;
    if (property == MaterialProperty::AttenuationDistance && !std::isfinite(value[0])) {
      ImGui::TextDisabled("Unlimited");
      ImGui::SameLine();
      if (ImGui::Button("Set distance")) report([&] {
        MaterialPatch patch;
        patch.values.push_back({property, 1.0});
        commit(std::move(patch));
      });
    } else {
      const float width = ImGui::GetContentRegionAvail().x;
      const bool inlineReset = width >= minimumEditorWidth * .7f + resetWidth + style.ItemSpacing.x;
      ImGui::SetNextItemWidth(std::max(1.0f, width - (inlineReset ? resetWidth + style.ItemSpacing.x : 0.f)));
      constexpr double zero = 0.0, one = 1.0;
      constexpr auto flags = ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat;
      const bool bounded = unitMaterialProperty(property);
      bool changed;
      if (color) {
        changed = ImGui::DragScalarN("##Value", ImGuiDataType_Double, value.data(), number.components,
                                    .003f, &zero, &one, "%.6g", flags | ImGuiSliderFlags_ColorMarkers);
      } else if (bounded) {
        changed = ImGui::SliderScalarN("##Value", ImGuiDataType_Double, value.data(), 1, &zero, &one, "%.6g", flags);
      } else {
        changed = ImGui::InputScalarN("##Value", ImGuiDataType_Double, value.data(), 1, nullptr, nullptr, "%.9g");
      }
      const bool activated = ImGui::IsItemActivated();
      const bool deactivated = ImGui::IsItemDeactivated();
      const bool typing = !bounded || ImGui::TempInputIsActive(ImGui::GetItemID());
      if (!cancelNumeric && (activated || changed) && materialDraftProperty_ != property) report([&] {
        finishMaterialInspectorGesture(false);
        materialDraftProperty_ = property;
        materialNumericDraft_ = value;
      });
      if (!cancelNumeric && materialDraftProperty_ == property) {
        draftDrawn = true;
        materialNumericDraft_ = value;
        if (changed && !typing && !deactivated) report([&] {
          if (!materialGesture_ && nextMaterialGesture_ > ((uint64_t(1) << 53) - 1))
            throw std::overflow_error("Material gesture identities exhausted");
          container::material::GltfMaterialEditRequest request;
          request.sourceMaterial = snapshot.target.sourceMaterial;
          request.gestureId = materialGesture_ ? materialGesture_ : nextMaterialGesture_;
          request.phase = materialGesture_ ? MaterialPhase::Update : MaterialPhase::Begin;
          request.patch.values.push_back({property, materialNumericValue(value, number.components)});
          queueMaterialEditRequest({snapshot.target, std::move(request)});
          if (!materialGesture_) materialGesture_ = nextMaterialGesture_++;
        });
        if (deactivated) report([&] {finishMaterialInspectorGesture(false);});
      }
      if (bounded)
        ShowItemTooltip(color ? "Drag a channel or Ctrl+click to type a value" : "Drag the slider or Ctrl+click to type a value");
      if (inlineReset) ImGui::SameLine();
    }
    if (ImGui::Button("Reset")) report([&] {
      MaterialPatch patch;
      patch.values.push_back({property, std::monostate{}});
      commit(std::move(patch));
    });
    if (ImGui::IsItemHovered()) {
      ImGui::BeginTooltip();
      ImGui::TextUnformatted("Restore the default");
      for (size_t component = 0; component < number.components; ++component) {
        if (component) ImGui::SameLine();
        if (std::isfinite(number.defaults[component])) ImGui::Text("%.6g", number.defaults[component]);
        else ImGui::TextUnformatted("Unlimited");
      }
      ImGui::EndTooltip();
    }
    ImGui::EndDisabled();
    if (dependency) ImGui::TextDisabled("%s", dependency);
    if (number.animated) {
      std::string evaluated = "Playback value";
      for (size_t component = 0; component < number.components; ++component) {
        char formatted[48];
        std::snprintf(formatted, sizeof(formatted), "  %.6g", number.evaluated[component]);
        evaluated += formatted;
      }
      ImGui::TextWrapped("%s", evaluated.c_str());
    }
    ImGui::PopID();
  };

  ImGui::SeparatorText("Surface appearance");
  for (const auto property : {MaterialProperty::BaseColor, MaterialProperty::Metallic,
                              MaterialProperty::Roughness, MaterialProperty::Emissive})
    drawFactor(property);

  if (ImGui::CollapsingHeader("Opacity and surface detail", ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(factorsBlocked);
    setLabeledWidth("Alpha mode");
    int alpha = int(snapshot.alphaMode);
    if (ImGui::Combo("Alpha mode", &alpha, "Opaque\0Mask\0Blend\0")) report([&] {
      MaterialPatch patch;
      patch.alphaMode = container::geometry::gltf::GltfMaterialAlphaMode(alpha);
      commit(std::move(patch));
    });
    bool sided = snapshot.doubleSided;
    if (ImGui::Checkbox("Double-sided", &sided)) report([&] {
      MaterialPatch patch;
      patch.doubleSided = sided;
      commit(std::move(patch));
    });
    ImGui::EndDisabled();
    for (const auto property : {MaterialProperty::AlphaCutoff, MaterialProperty::NormalScale, MaterialProperty::OcclusionStrength})
      drawFactor(property);
  }

  if(ImGui::TreeNodeEx("Texture slots", ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth)) {
    using TextureSlot=container::geometry::gltf::GltfMaterialTextureSlot;
    using TextureOperation=container::material::MaterialTextureEditOperation;
    using TextureRequest=container::material::GltfMaterialTextureEditRequest;
    const bool transactionPending=factorsBlocked || materialTextureEditRequest_ || materialBindingOperationRequest_ || materialBindingSelectionRequest_ || materialRetirementRequest_ || materialCatalogSelectionRequest_ || resourceCatalogActionPending();
    if(!snapshot.textureEditingError.empty()) ImGui::TextWrapped("%s",snapshot.textureEditingError.c_str());
    if(!snapshot.textureEditingAvailable) ImGui::TextDisabled("Texture editing is unavailable for this material.");
    for(const auto& info:container::geometry::gltf::GltfMaterialTextureSlotRegistry()) {
      const auto index=size_t(info.slot);const auto& slot=snapshot.textureSlots[index];
      // A packed SG source shares one Color resource. Collapse its reciprocal
      // pair, while keeping an empty packed-source row beside legacy roughness.
      if(slot.coupledSlot && size_t(*slot.coupledSlot)<index &&
          snapshot.textureSlots[size_t(*slot.coupledSlot)].coupledSlot==info.slot) continue;
      ImGui::PushID(int(index));
      const auto* label=slot.label.empty()?info.label.data():slot.label.c_str();
      if(ImGui::TreeNode(label)) {
        if(slot.coupledSlot) ImGui::TextWrapped("Shared source with %s",
            container::geometry::gltf::GltfMaterialTextureSlotDescription(*slot.coupledSlot).label.data());
        ImGui::TextDisabled("%s",slot.coupledSlot?"sRGB color / linear alpha":slot.srgb?"sRGB color":"Linear data");
        if(slot.bound) ImGui::TextWrapped("File: %s",slot.file.empty()?"Retained image":slot.file.c_str());
        else ImGui::TextDisabled("Empty texture slot");
        if(!slot.error.empty()) ImGui::TextWrapped("%s",slot.error.c_str());
        auto& draft=materialTextureDrafts_[index];
        if(!draft.initialized || draft.authoredTexture!=slot.authoredTexture || draft.evaluatedTexture!=slot.evaluatedTexture) {
          auto path=std::move(draft.path);
          draft={};draft.initialized=true;draft.authoredTexture=slot.authoredTexture;draft.evaluatedTexture=slot.evaluatedTexture;
          // File identity can be an embedded label or an asset-relative URI.
          // Keep only a path the user entered, including after a successful
          // replacement, so repeating it never treats that label as a file.
          draft.path=std::move(path);
        }
        draft.resourceRevision=snapshot.resourceRevision;
        if(!draft.mappingDirty) {
          draft.texCoord=slot.texCoord;draft.channel=slot.channel;draft.offset=slot.offset;draft.scale=slot.scale;draft.rotation=slot.rotation;
        }
        if(!draft.samplerDirty) draft.sampler=slot.sampler;
        if(draft.sourceTexture && std::ranges::find(snapshot.textureChoices,*draft.sourceTexture,&MaterialTextureChoice::sourceTexture)==snapshot.textureChoices.end())
          draft.sourceTexture.reset();
        const auto mappingPatch=[&] {
          container::geometry::gltf::GltfMaterialTextureMappingPatch patch;
          if(draft.texCoord!=slot.texCoord) patch.texCoord=draft.texCoord;
          if(slot.channelEditable && draft.channel!=slot.channel) patch.channel=draft.channel;
          if(draft.offset!=slot.offset) patch.offset=draft.offset;
          if(draft.scale!=slot.scale) patch.scale=draft.scale;
          if(draft.rotation!=slot.rotation) patch.rotation=draft.rotation;
          return patch;
        };
        const auto request=[&](TextureOperation operation) {
          TextureRequest value;value.sourceMaterial=snapshot.target.sourceMaterial;value.slot=info.slot;
          value.operation=operation;value.expectedResourceRevision=snapshot.resourceRevision;return value;
        };
        const auto queue=[&](TextureRequest value) {queueMaterialTextureEditRequest({snapshot.target,std::move(value)});};
        ImGui::BeginDisabled(!snapshot.textureEditingAvailable || !slot.available || transactionPending);
        ImGui::InputTextWithHint("Image path","PNG, JPEG, DDS, KTX2 or other supported image",&draft.path);
        ImGui::BeginDisabled(draft.path.empty());
        if(ImGui::Button(slot.bound?"Replace from file":"Import image")) report([&] {
          auto value=request(TextureOperation::ImportFile);value.path=draft.path;
          if(slot.samplerEditable) value.sampler=draft.sampler;
          if(slot.mappingEditable && draft.mappingDirty) value.mapping=mappingPatch();
          queue(std::move(value));
        });
        ImGui::EndDisabled();ImGui::SameLine();ImGui::BeginDisabled(!slot.bound);
        if(ImGui::Button("Clear slot")) report([&] {queue(request(TextureOperation::Clear));});
        ImGui::EndDisabled();
        const auto selected=std::ranges::find_if(snapshot.textureChoices,[&](const auto& choice) {
          return draft.sourceTexture && choice.sourceTexture==*draft.sourceTexture;
        });
        if(ImGui::BeginCombo("Existing image",selected==snapshot.textureChoices.end()?"Choose a texture":selected->label.c_str())) {
          ImGuiListClipper clipper;clipper.Begin(int(snapshot.textureChoices.size()));
          while(clipper.Step()) for(int row=clipper.DisplayStart;row<clipper.DisplayEnd;++row) {
            const auto& choice=snapshot.textureChoices[size_t(row)];ImGui::PushID(int(choice.sourceTexture));
            ImGui::BeginDisabled(!(slot.srgb?choice.colorAvailable:choice.dataAvailable));
            if(ImGui::Selectable(choice.label.c_str(),draft.sourceTexture==choice.sourceTexture)) draft.sourceTexture=choice.sourceTexture;
            ImGui::EndDisabled();
            if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !choice.file.empty()) ImGui::SetTooltip("%s",choice.file.c_str());
            ImGui::PopID();
          }
          ImGui::EndCombo();
        }
        ImGui::BeginDisabled(!draft.sourceTexture);
        if(ImGui::Button("Use selected texture")) report([&] {
          auto value=request(TextureOperation::BindExisting);value.sourceTexture=draft.sourceTexture;
          if(slot.samplerEditable && draft.samplerDirty) value.sampler=draft.sampler;
          if(slot.mappingEditable && draft.mappingDirty) value.mapping=mappingPatch();
          queue(std::move(value));
        });
        ImGui::EndDisabled();
        if(ImGui::TreeNode("UV mapping")) {
          ImGui::BeginDisabled(!slot.bound || !slot.mappingEditable);
          int uv=int(draft.texCoord);
          if(ImGui::Combo("Coordinates",&uv,"UV0\0UV1\0")) {draft.texCoord=uint32_t(uv);draft.mappingDirty=true;}
          if(slot.channelEditable) {
            int channel=int(draft.channel);
            if(ImGui::Combo("Channel",&channel,"Red\0Green\0Blue\0Alpha\0RGB\0")) {draft.channel=uint32_t(channel);draft.mappingDirty=true;}
          } else ImGui::TextDisabled("Channels are defined by this material slot.");
          draft.mappingDirty|=ImGui::InputScalarN("Offset",ImGuiDataType_Double,draft.offset.data(),2,nullptr,nullptr,"%.6g");
          draft.mappingDirty|=ImGui::InputScalarN("Scale",ImGuiDataType_Double,draft.scale.data(),2,nullptr,nullptr,"%.6g");
          draft.mappingDirty|=ImGui::InputDouble("Rotation (radians)",&draft.rotation,0.,0.,"%.6g");
          ImGui::BeginDisabled(container::material::MaterialTextureMappingEmpty(mappingPatch()));
          if(ImGui::Button("Apply mapping")) report([&] {auto value=request(TextureOperation::EditMapping);value.mapping=mappingPatch();queue(std::move(value));});
          ImGui::EndDisabled();ImGui::SameLine();
          if(ImGui::Button("Reset mapping")) report([&] {
            auto value=request(TextureOperation::EditMapping);value.mapping.texCoord=std::monostate{};
            value.mapping.offset=std::monostate{};value.mapping.scale=std::monostate{};value.mapping.rotation=std::monostate{};
            if(slot.channelEditable) value.mapping.channel=std::monostate{};queue(std::move(value));
          });
          ImGui::SameLine();if(ImGui::Button("Cancel mapping")) draft.mappingDirty=false;
          ImGui::EndDisabled();ImGui::TreePop();
        }
        if(ImGui::TreeNode("Sampler")) {
          ImGui::BeginDisabled(!slot.samplerEditable);
          const auto samplerCombo=[&](const char* name,int& value,const char* labels,std::span<const int> values) {
            int selected=0;for(size_t i=0;i<values.size();++i) if(values[i]==value) selected=int(i);
            if(ImGui::Combo(name,&selected,labels)) {value=values[size_t(selected)];draft.samplerDirty=true;}
          };
          static constexpr std::array minValues{-1,9728,9729,9984,9985,9986,9987};
          static constexpr std::array magValues{-1,9728,9729};
          static constexpr std::array wrapValues{10497,33071,33648};
          samplerCombo("Minification",draft.sampler.minFilter,"Default (trilinear)\0Nearest\0Linear\0Nearest, nearest mip\0Linear, nearest mip\0Nearest, linear mip\0Linear, linear mip\0",minValues);
          samplerCombo("Magnification",draft.sampler.magFilter,"Default (linear)\0Nearest\0Linear\0",magValues);
          samplerCombo("Wrap U",draft.sampler.wrapS,"Repeat\0Clamp to edge\0Mirrored repeat\0",wrapValues);
          samplerCombo("Wrap V",draft.sampler.wrapT,"Repeat\0Clamp to edge\0Mirrored repeat\0",wrapValues);
          ImGui::BeginDisabled(!slot.bound || !draft.samplerDirty || draft.sampler==slot.sampler);
          if(ImGui::Button("Apply sampler")) report([&] {auto value=request(TextureOperation::EditSampler);value.sampler=draft.sampler;queue(std::move(value));});
          ImGui::EndDisabled();ImGui::SameLine();if(ImGui::Button("Cancel sampler")) draft.samplerDirty=false;
          ImGui::TextDisabled("A shared image keeps its other material bindings.");
          ImGui::EndDisabled();ImGui::TreePop();
        }
        ImGui::EndDisabled();ImGui::TreePop();
      }
      ImGui::PopID();
    }
    ImGui::TreePop();
  }
  if (ImGui::CollapsingHeader("Advanced shading")) {
    for (size_t i = 0; i < snapshot.extensions.size(); ++i) {
      bool enabled = snapshot.extensions[i];
      if (!ImGui::TreeNodeEx(kMaterialExtensionLabels[i], enabled ? ImGuiTreeNodeFlags_DefaultOpen : 0))
        continue;
      ImGui::BeginDisabled(factorsBlocked || (enabled && snapshot.animatedExtensions[i]));
      if (ImGui::Checkbox("Enabled", &enabled)) report([&] {
        MaterialPatch patch;
        patch.extensions.push_back({MaterialExtension(i), enabled});
        commit(std::move(patch));
      });
      ImGui::EndDisabled();
      if (snapshot.animatedExtensions[i]) {
        ImGui::SameLine();
        ImGui::TextDisabled("Used by animation");
      }
      for (const auto& info : container::geometry::gltf::GltfMaterialPropertyRegistry())
        if (info.extension == MaterialExtension(i)) drawFactor(info.property);
      ImGui::TreePop();
    }
  }
  if (materialDraftProperty_ && !draftDrawn)
    report([&] {finishMaterialInspectorGesture(false);});
  if ((snapshot.bindingOperationsAvailable || !snapshot.bindingOperationsError.empty()) &&
      ImGui::CollapsingHeader("Material assignment"))
    drawAssignment();
  drawLibraries();
}

GuiPanelBounds constrainGuiPanelToWorkArea(glm::vec2 workPosition,
                                          glm::vec2 workSize,
                                          GuiPanelBounds panel) {
  for (int axis = 0; axis < 2; ++axis) {
    if (!std::isfinite(workPosition[axis])) workPosition[axis] = 0.0f;
    if (!std::isfinite(workSize[axis])) workSize[axis] = 1.0f;
    workSize[axis] = std::max(workSize[axis], 1.0f);
    const float margin = std::min(8.0f, (workSize[axis] - 1.0f) * 0.5f);
    const float maximumSize = workSize[axis] - 2.0f * margin;
    const float minimumSize = std::min(maximumSize, axis == 0 ? 360.0f : 180.0f);
    if (!std::isfinite(panel.size[axis])) panel.size[axis] = minimumSize;
    panel.size[axis] = std::clamp(panel.size[axis], minimumSize, maximumSize);
    if (!std::isfinite(panel.position[axis]))
      panel.position[axis] = workPosition[axis] + margin;
    panel.position[axis] = std::clamp(
        panel.position[axis], workPosition[axis] + margin,
        workPosition[axis] + workSize[axis] - margin - panel.size[axis]);
  }
  return panel;
}

GuiWorkspaceLayout buildGuiWorkspaceLayout(glm::vec2 workPosition,
                                           glm::vec2 workSize, float scale,
                                           bool showSensors, bool showReplay) {
  workSize = glm::max(workSize, glm::vec2(0.0f));
  if (!std::isfinite(scale) || scale <= 0.0f) {
    scale = 1.0f;
  }
  GuiWorkspaceLayout layout{.center = {workPosition, workSize}};
  if (!showSensors && !showReplay) {
    return layout;
  }

  const float sidebarWidth =
      std::min(workSize.x * 0.42f,
               std::clamp(workSize.x * 0.30f, 270.0f * scale, 420.0f * scale));
  layout.center.size.x -= sidebarWidth;
  const glm::vec2 sidebarOrigin =
      workPosition + glm::vec2(layout.center.size.x, 0.0f);
  const float sensorHeight =
      showSensors ? workSize.y * (showReplay ? 0.63f : 1.0f) : 0.0f;
  if (showSensors) {
    layout.sensor = {sidebarOrigin, {sidebarWidth, sensorHeight}};
  }
  if (showReplay) {
    layout.replay = {sidebarOrigin + glm::vec2(0.0f, sensorHeight),
                     {sidebarWidth, workSize.y - sensorHeight}};
  }
  return layout;
}

bool isGltfMergePath(std::string_view path) {
  if (path.empty() || path.find('\0') != std::string_view::npos) return false;
  const auto extension = ToLowerAscii(container::util::pathToUtf8(
      container::util::pathFromUtf8(path).extension()));
  return extension == ".gltf" || extension == ".glb";
}

std::optional<size_t> drawSampleModelList(
    std::span<const SampleModelOption> models, std::string &filter,
    int selectedIndex, bool gltfOnly) {
  ImGui::InputTextWithHint("##SampleModelFilter", "Search model or path", &filter);
  const std::string search = ToLowerAscii(filter);
  std::vector<size_t> matches;
  matches.reserve(models.size());
  int selectedMatch = -1;
  size_t eligibleCount = 0;
  for (size_t index = 0; index < models.size(); ++index) {
    if (gltfOnly && !isGltfMergePath(models[index].path)) continue;
    ++eligibleCount;
    if (!search.empty() &&
        ToLowerAscii(models[index].label).find(search) == std::string::npos &&
        ToLowerAscii(models[index].path).find(search) == std::string::npos)
      continue;
    if (selectedIndex >= 0 && index == static_cast<size_t>(selectedIndex))
      selectedMatch = static_cast<int>(matches.size());
    matches.push_back(index);
  }
  ImGui::Text("%zu / %zu models", matches.size(), eligibleCount);
  const float height = std::min(
      ImGui::GetTextLineHeightWithSpacing() * 12.0f,
      std::max(60.0f, ImGui::GetMainViewport()->WorkSize.y * 0.5f));
  std::optional<size_t> choice;
  if (ImGui::BeginChild("SampleModelList", ImVec2(0.0f, height))) {
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(std::min<size_t>(
        matches.size(), static_cast<size_t>(std::numeric_limits<int>::max()))));
    if (ImGui::IsWindowAppearing() && selectedMatch >= 0)
      clipper.IncludeItemByIndex(selectedMatch);
    while (clipper.Step()) {
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const size_t index = matches[static_cast<size_t>(row)];
        const bool selected = static_cast<int>(index) == selectedIndex;
        ImGui::PushID(static_cast<int>(index));
        if (ImGui::Selectable(models[index].label.c_str(), selected))
          choice = index;
        ShowItemTooltip(models[index].path);
        if (selected) ImGui::SetItemDefaultFocus();
        ImGui::PopID();
      }
    }
    if (matches.empty()) ImGui::TextDisabled("No matching models");
  }
  ImGui::EndChild();
  return choice;
}

void GuiManager::drawSceneNodeControls(
    const container::scene::SceneGraph &sceneGraph, uint32_t selectedNode,
    const TransformControls &selectedTransform,
    const std::function<void(uint32_t)> &selectNode,
    const std::function<void(uint32_t, const TransformControls &)> &applyTransform) {
  const auto &renderableNodes = sceneGraph.renderableNodes();
  bool selectionChanged = false;
  if (!renderableNodes.empty()) {
    const auto *selectedEntry = sceneGraph.getNode(selectedNode);
    uint32_t activeMeshNode = selectedEntry && selectedEntry->renderable
        ? selectedNode : container::scene::SceneGraph::kInvalidNode;

    std::string selectedLabel =
        activeMeshNode == container::scene::SceneGraph::kInvalidNode
            ? "None"
            : "Node " + std::to_string(activeMeshNode);
    if (activeMeshNode != container::scene::SceneGraph::kInvalidNode) {
      if (const auto *node = sceneGraph.getNode(activeMeshNode);
          node != nullptr &&
          node->primitiveIndex != container::scene::SceneGraph::kInvalidNode) {
        selectedLabel += " / Primitive " + std::to_string(node->primitiveIndex);
      }
    }

    if (ImGui::BeginCombo("Mesh", selectedLabel.c_str())) {
      const bool noneSelected =
          activeMeshNode == container::scene::SceneGraph::kInvalidNode;
      if (ImGui::Selectable("None", noneSelected)) {
        activeMeshNode = container::scene::SceneGraph::kInvalidNode;
        selectionChanged = activeMeshNode != selectedNode;
        selectNode(activeMeshNode);
      }
      if (noneSelected) {
        ImGui::SetItemDefaultFocus();
      }
      ImGuiListClipper clipper;
      const auto count = static_cast<int>(std::min<size_t>(
          renderableNodes.size(), static_cast<size_t>(std::numeric_limits<int>::max())));
      clipper.Begin(count, ImGui::GetTextLineHeightWithSpacing());
      // Include the selected mesh on opening so default focus can scroll to
      // it, even when most rows are clipped. Closed frames need no list scan.
      if (ImGui::IsWindowAppearing() && !noneSelected) {
        const auto found = std::ranges::find(renderableNodes, activeMeshNode);
        const auto row = found - renderableNodes.begin();
        if (row < count)
          clipper.IncludeItemByIndex(static_cast<int>(row));
      }
      while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
          const auto nodeIndex = renderableNodes[static_cast<size_t>(row)];
          std::string label = "Node " + std::to_string(nodeIndex);
          if (const auto *node = sceneGraph.getNode(nodeIndex);
              node != nullptr && node->primitiveIndex !=
                                     container::scene::SceneGraph::kInvalidNode) {
            label += " / Primitive " + std::to_string(node->primitiveIndex);
          }
          const bool selected = nodeIndex == activeMeshNode;
          if (ImGui::Selectable(label.c_str(), selected)) {
            activeMeshNode = nodeIndex;
            selectionChanged = activeMeshNode != selectedNode;
            selectNode(nodeIndex);
          }
          if (selected) {
            ImGui::SetItemDefaultFocus();
          }
        }
      }
      ImGui::EndCombo();
    }
  }
  // This snapshot belongs to the selection at entry. A picker choice needs a
  // fresh snapshot next frame before its transform can be edited.
  if (!selectionChanged) {
    if (const auto *selected = sceneGraph.getNode(selectedNode)) {
      auto editable = selectedTransform;
      const bool linkedReadOnly = linkedNodeReadOnly_ && linkedNodeReadOnly_(selectedNode);
      if (linkedReadOnly) ImGui::TextDisabled("Linked asset (read-only)");
      ImGui::BeginDisabled(linkedReadOnly);
      if (DrawTransformControls(
              selected->renderable ? "Mesh Transform" : "Node Transform", editable,
              true, 0.05f, &sceneEditGesture_, &nextSceneEditGesture_,
              &sceneEditGestureActive_))
        applyTransform(selectedNode, editable);
      if (selected->renderable && ImGui::SmallButton("Align components…"))
        openComponentAlignment();
      ImGui::EndDisabled();
    }
  }
}

void GuiManager::drawSceneHierarchy(
    const container::scene::SceneGraph &sceneGraph, uint32_t rootSceneNode,
    uint32_t selectedMeshNode,
    const std::function<void(uint32_t)> &selectSceneNode,
    const std::function<void(uint32_t)> &focusSceneNode,
    const std::function<void(uint32_t, bool)> &setSceneNodeVisible,
    const std::function<void(uint32_t, std::optional<uint32_t>)>
        &reparentSceneNode,
    const std::function<void(uint32_t, bool)> &setSceneNodeSelectable,
    const std::function<void(uint32_t, bool)> &setSceneNodeHoverable,
    const std::function<void(std::optional<uint32_t>)> &setSceneIsolation) {
  if (sceneHierarchyRowPopup_.popupId &&
      (sceneHierarchyRowPopup_.graphIdentity != sceneGraph.identity() ||
       sceneHierarchyRowPopup_.nodeIncarnation != sceneGraph.nodeIncarnation(sceneHierarchyRowPopup_.nodeIndex) ||
       !sceneGraph.isNodeInActiveHierarchy(sceneHierarchyRowPopup_.nodeIndex)))
    CloseSceneHierarchyPopup(std::exchange(sceneHierarchyRowPopup_, {}).popupId);
  auto& inlineEdit = sceneNodeInlineRename_;
  const std::function<void()> cancelInline = [this] { CancelInlineSceneRename(sceneNodeInlineRename_); };
  if (inlineEdit.active) {
    const auto* target = sceneGraph.getNode(inlineEdit.node);
    if (inlineEdit.graphIdentity != sceneGraph.identity() ||
        inlineEdit.hierarchyRevision != sceneGraph.hierarchyRevision() ||
        !target || target->retired || target->name != inlineEdit.originalName ||
        !sceneGraph.isNodeInActiveHierarchy(inlineEdit.node))
      cancelInline();
  }
  const bool modalActive = sceneNodeAuthoringUi_.openRequested ||
                          ImGui::IsPopupOpen("###SceneNodeAuthoring");
  const std::function<void(uint32_t)> beginInline = [this, &sceneGraph, modalActive](uint32_t selected) {
    try {
      if (modalActive) throw std::invalid_argument("Finish or cancel the open node editor first");
      const auto target = container::scene::ResolveSceneNodeAuthoringTarget(sceneGraph, selected,
          container::scene::SceneNodeAuthoringPurpose::Rename);
      if (linkedNodeReadOnly_ && linkedNodeReadOnly_(target))
        throw std::invalid_argument("This linked asset is read-only. Use Make Editable first.");
      const auto& name = sceneGraph.getNode(target)->name;
      if (name.size() > 4096 || name.find('\0') != std::string::npos)
        throw std::invalid_argument("Use Rename... to replace this imported name");
      if (sceneNodeInlineRenameSession_ == UINT64_MAX)
        throw std::overflow_error("Inline rename session limit reached");
      SceneNodeInlineRenameUiState draft;
      draft.graphIdentity = sceneGraph.identity(); draft.hierarchyRevision = sceneGraph.hierarchyRevision();
      draft.session = ++sceneNodeInlineRenameSession_; draft.node = target; draft.originalName = name;
      std::copy(name.begin(), name.end(), draft.name.begin());
      draft.active = draft.focusRequested = draft.revealRequested = true;
      // setExpanded only marks the cache dirty. Context-menu callbacks run
      // during row iteration, so its row storage must not be rebuilt here.
      size_t visited{};
      for (auto parent = sceneGraph.getNode(target)->parent; parent != container::scene::SceneGraph::kInvalidNode;
           parent = sceneGraph.getNode(parent)->parent) {
        if (!sceneGraph.getNode(parent) || ++visited > sceneGraph.nodeCount())
          throw std::invalid_argument("Inline rename has invalid target ancestry");
        sceneHierarchyCache_.setExpanded(parent, true);
      }
      CancelInlineSceneRename(sceneNodeInlineRename_); sceneNodeInlineRename_ = std::move(draft);
    } catch (const std::exception& error) { setStatusMessage(error.what()); }
  };
  const std::function<void()> commitInline = [this, &sceneGraph, cancelInline] {
    auto& draft = sceneNodeInlineRename_;
    if (!draft.active) return;
    try {
      if (draft.graphIdentity != sceneGraph.identity() || draft.hierarchyRevision != sceneGraph.hierarchyRevision() ||
          !sceneGraph.getNode(draft.node) || sceneGraph.getNode(draft.node)->name != draft.originalName ||
          container::scene::ResolveSceneNodeAuthoringTarget(sceneGraph, draft.node,
              container::scene::SceneNodeAuthoringPurpose::Rename) != draft.node) {
        cancelInline(); return;
      }
      const std::string name(draft.name.data());
      if (name != draft.originalName)
        queueSceneNodeAuthoringRequest({SceneNodeAuthoringAction::Rename, draft.graphIdentity,
            draft.node, name, sceneGraph.nodeIncarnation(draft.node)});
      cancelInline();
    } catch (const std::exception& error) {
      draft.error = error.what(); draft.focusRequested = true;
      setStatusMessage(draft.error);
    }
  };
  const std::function<void(uint32_t, SceneNodeAuthoringAction)> authorNode =
      [this, &sceneGraph](uint32_t selected, SceneNodeAuthoringAction action) {
        try {
          if (action == SceneNodeAuthoringAction::MakeEditable) {
            CancelInlineSceneRename(sceneNodeInlineRename_);
            queueSceneNodeAuthoringRequest({action, sceneGraph.identity(), selected, {},
                sceneGraph.nodeIncarnation(selected)});
            return;
          }
          const auto purpose = action == SceneNodeAuthoringAction::Rename
              ? container::scene::SceneNodeAuthoringPurpose::Rename
              : action == SceneNodeAuthoringAction::CreateEmpty
                  ? container::scene::SceneNodeAuthoringPurpose::CreateEmptyChild
                  : action == SceneNodeAuthoringAction::DuplicateSubtree
                      ? container::scene::SceneNodeAuthoringPurpose::DuplicateSubtree
                      : container::scene::SceneNodeAuthoringPurpose::DeleteSubtree;
          const auto target = container::scene::ResolveSceneNodeAuthoringTarget(
              sceneGraph, selected, purpose);
          if (linkedNodeReadOnly_ && linkedNodeReadOnly_(target))
            throw std::invalid_argument("This linked asset is read-only. Use Make Editable first.");
          CancelInlineSceneRename(sceneNodeInlineRename_);
          sceneNodeAuthoringUi_.request = {action, sceneGraph.identity(), target,
              action == SceneNodeAuthoringAction::CreateEmpty
                  ? "Empty" : sceneGraph.getNode(target)->name,
              sceneGraph.nodeIncarnation(target)};
          sceneNodeAuthoringUi_.hierarchyRevision = sceneGraph.hierarchyRevision();
          if(action == SceneNodeAuthoringAction::DuplicateSubtree) {
            auto& name=sceneNodeAuthoringUi_.request.name;
            name = name.empty() ? "Node copy" : name + " copy";
            try { container::scene::ValidateSceneNodeName(name); }
            catch(const std::invalid_argument&) { name="Node copy"; }
          }
          sceneNodeAuthoringUi_.error.clear();
          sceneNodeAuthoringUi_.openRequested = true;
        } catch (const std::exception& error) {
          setStatusMessage(error.what());
        }
      };
  DrawSceneHierarchyPanel(
      sceneGraph,
      SceneHierarchyPanelActions{.rowPopup = sceneHierarchyRowPopup_,
                                 .rootSceneNode = rootSceneNode,
                                 .selectedMeshNode = selectedMeshNode,
                                 .selectSceneNode = &selectSceneNode,
                                 .focusSceneNode = &focusSceneNode,
                                 .setSceneNodeVisible = &setSceneNodeVisible,
                                 .reparentSceneNode = &reparentSceneNode,
                                 .setSceneNodeSelectable = &setSceneNodeSelectable,
                                 .setSceneNodeHoverable = &setSceneNodeHoverable,
                                 .authorSceneNode = &authorNode,
                                 .inlineRename = &sceneNodeInlineRename_,
                                 .beginInlineRename = &beginInline,
                                 .commitInlineRename = &commitInline,
                                 .cancelInlineRename = &cancelInline,
                                 .linkedReadOnly = &linkedNodeReadOnly_,
                                 .canMakeLinkedEditable = &canMakeLinkedNodeEditable_,
                                 .setSceneIsolation = setSceneIsolation,
                                 .visibilityReadOnly = !renderSetupState_.activeName.empty()},
      sceneHierarchyParentCandidateCache_, sceneHierarchyCache_,
      sceneHierarchySubmittedRows_);

  auto& edit = sceneNodeAuthoringUi_;
  const char* title = edit.request.action == SceneNodeAuthoringAction::Rename
      ? "Rename node###SceneNodeAuthoring"
      : edit.request.action == SceneNodeAuthoringAction::CreateEmpty
          ? "Add empty child###SceneNodeAuthoring"
          : edit.request.action == SceneNodeAuthoringAction::DuplicateSubtree
              ? "Duplicate subtree###SceneNodeAuthoring" : "Delete subtree###SceneNodeAuthoring";
  const bool opening = std::exchange(edit.openRequested, false);
  if (opening) ImGui::OpenPopup(title);
  if (ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    edit.popupId = ImGui::GetCurrentContext()->BeginPopupStack.back().PopupId;
    if (edit.request.graphIdentity != sceneGraph.identity() ||
        edit.hierarchyRevision != sceneGraph.hierarchyRevision() ||
        edit.request.nodeIncarnation != sceneGraph.nodeIncarnation(edit.request.node) ||
        sceneGraph.isNodeRetired(edit.request.node)) {
      ImGui::CloseCurrentPopup();
      edit = {};
    } else {
      const bool deleting = edit.request.action == SceneNodeAuthoringAction::DeleteSubtree;
      bool enter = false;
      if (deleting) {
        ImGui::TextWrapped("Delete %s and its children?", edit.request.name.empty()
            ? "this node" : edit.request.name.c_str());
        ImGui::TextDisabled("Undo restores the subtree.");
        if (gltfAnimationControls().selectedClip >= 0)
          ImGui::TextDisabled("Animation pauses at the current pose.");
      } else {
        if (opening) ImGui::SetKeyboardFocusHere();
        enter = ImGui::InputText("Name", &edit.request.name, ImGuiInputTextFlags_EnterReturnsTrue);
      }
      if (!edit.error.empty()) ImGui::TextWrapped("%s", edit.error.c_str());
      if (ImGui::Button(deleting ? "Delete" : "Apply") || enter) {
        try {
          queueSceneNodeAuthoringRequest(edit.request);
          ImGui::CloseCurrentPopup();
        } catch (const std::exception& error) {
          edit.error = error.what();
        }
      }
      ImGui::SameLine();
      if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
}

void GuiManager::queueSceneNodeAuthoringRequest(SceneNodeAuthoringRequest request) {
  if (request.action != SceneNodeAuthoringAction::Rename &&
      request.action != SceneNodeAuthoringAction::CreateEmpty &&
      request.action != SceneNodeAuthoringAction::DuplicateSubtree &&
      request.action != SceneNodeAuthoringAction::DeleteSubtree &&
      request.action != SceneNodeAuthoringAction::MakeEditable)
    throw std::invalid_argument("Unknown scene node authoring action");
  if (request.action != SceneNodeAuthoringAction::DeleteSubtree &&
      request.action != SceneNodeAuthoringAction::MakeEditable &&
      !(request.action == SceneNodeAuthoringAction::DuplicateSubtree && request.name.empty()))
    container::scene::ValidateSceneNodeName(request.name);
  if (!request.graphIdentity || !request.nodeIncarnation || request.node == container::scene::SceneGraph::kInvalidNode)
    throw std::invalid_argument("Choose a scene node before editing its name or children");
  sceneNodeAuthoringRequest_ = std::move(request);
}

std::optional<SceneNodeAuthoringRequest> GuiManager::consumeSceneNodeAuthoringRequest() {
  return std::exchange(sceneNodeAuthoringRequest_, std::nullopt);
}

void GuiManager::resetSceneNodeAuthoring() {
  CancelInlineSceneRename(sceneNodeInlineRename_);
  CloseSceneHierarchyPopup(std::exchange(sceneHierarchyRowPopup_, {}).popupId);
  CloseSceneHierarchyPopup(std::exchange(sceneNodeAuthoringUi_, {}).popupId);
  sceneNodeAuthoringRequest_.reset();
}

void GuiManager::setSceneHierarchyNodeExpanded(
    const container::scene::SceneGraph &sceneGraph, uint32_t nodeIndex,
    bool expanded) {
  sceneHierarchyCache_.refresh(sceneGraph);
  sceneHierarchyCache_.setExpanded(nodeIndex, expanded);
}

namespace {

bool selectableAssetName(const char* id, std::string_view label, bool selected,
                         ImGuiSelectableFlags flags = ImGuiSelectableFlags_None,
                         float rowHeight = 0.0f) {
  ImVec2 origin = ImGui::GetCursorScreenPos();
  // Draw authored names separately from ImGui's label/ID syntax.
  const ImVec2 size = ImGui::CalcTextSize(label.data(), label.data() + label.size(), false);
  const bool chosen = ImGui::Selectable(
      id, selected, flags, rowHeight > 0.0f ? ImVec2(0.0f, rowHeight) : size);
  origin.y += std::max(0.0f, (rowHeight - size.y) * 0.5f);
  ImGui::GetWindowDrawList()->AddText(origin, ImGui::GetColorU32(ImGuiCol_Text),
                                     label.data(), label.data() + label.size());
  return chosen;
}

bool selectableBimStorey(const std::string &label, std::string_view id, bool selected) {
  if (id.empty()) return ImGui::Selectable(label.c_str(), selected);
  ImGui::PushID(static_cast<int>(ImHashData(id.data(), id.size())));
  const bool chosen = selectableAssetName("##exact-storey", label, selected);
  ImGui::PopID();
  return chosen;
}

} // namespace

void GuiManager::drawGltfSceneSelector() {
  auto& state = gltfSceneControls_;
  if (state.names.empty()) return;

  const auto sceneLabel = [&](size_t index) {
    return std::to_string(index) + ": " + state.names[index];
  };
  const std::string preview = state.selected >= 0 && size_t(state.selected) < state.names.size()
      ? sceneLabel(size_t(state.selected)) : "Scene";
  if (ImGui::BeginCombo("glTF scene", nullptr)) {
    for (size_t i = 0; i < state.names.size(); ++i) {
      ImGui::PushID(static_cast<int>(i));
      if (selectableAssetName("##scene", sceneLabel(i), state.selected == static_cast<int>(i)))
        state.requested = static_cast<int>(i);
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  if (ImGui::BeginComboPreview()) {
    ImGui::TextUnformatted(preview.data(), preview.data() + preview.size());
    ImGui::EndComboPreview();
  }
  if (!state.error.empty()) ImGui::TextWrapped("%s", state.error.c_str());
}

void GuiManager::drawMaterialVariantSelector() {
  auto &state = materialVariantControls_;
  if (state.names.empty()) return;

  const auto displayName = [](std::string_view name) {
    return name.empty() ? std::string_view("Unnamed variant") : name;
  };
  const std::string_view preview = state.selected >= 0 && size_t(state.selected) < state.names.size()
      ? displayName(state.names[size_t(state.selected)]) : "Default";
  if (ImGui::BeginCombo("Material variant", nullptr)) {
    if (ImGui::Selectable("Default", state.selected < 0)) state.requested = -1;
    for (size_t i = 0; i < state.names.size(); ++i) {
      ImGui::PushID(static_cast<int>(i));
      if (selectableAssetName("##variant", displayName(state.names[i]), state.selected == static_cast<int>(i)))
        state.requested = static_cast<int>(i);
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  if (ImGui::BeginComboPreview()) {
    ImGui::TextUnformatted(preview.data(), preview.data() + preview.size());
    ImGui::EndComboPreview();
  }
  if (ImGui::Button("Restore default materials")) state.requested = -1;
  if (!state.error.empty()) ImGui::TextWrapped("%s", state.error.c_str());
}

void GuiManager::setRenderSetupState(RenderSetupUiState state) {
  if (state.path != renderSetupState_.path) {
    renderSetupPathInput_ = state.path.empty() ? "render-setups.json" : state.path;
  }
  if (!std::ranges::contains(state.names, selectedRenderSetupName_)) {
    selectedRenderSetupName_ = state.activeName;
    if (selectedRenderSetupName_.empty() && !state.names.empty()) {
      selectedRenderSetupName_ = state.names.front();
    }
  }
  renderSetupState_ = std::move(state);
}

void GuiManager::drawRenderSetupControls() {
  if (!ImGui::TreeNode("Render Setups")) {
    return;
  }
  const auto &state = renderSetupState_;
  if (!state.status.empty()) {
    ImGui::TextWrapped("%s", WrapLongPathForImGui(state.status).c_str());
  }
  if (!state.available) {
    ImGui::TextDisabled("Load a primary glTF or GLB scene to use render setups.");
    ImGui::TreePop();
    return;
  }

  const auto queue = [this](RenderSetupAction action, std::string name = {},
                            std::string newName = {}, std::string path = {}) {
    if (!renderSetupRequest_) {
      renderSetupRequest_.emplace(RenderSetupRequest{
          action, std::move(name), std::move(newName), std::move(path)});
    }
  };
  const bool previewActive = !state.activeName.empty();
  if (previewActive) {
    ImGui::TextWrapped("Active preview %s", state.activeName.c_str());
    if (ImGui::Button("Deactivate preview")) {
      queue(RenderSetupAction::Deactivate);
    }
    ImGui::SetItemTooltip("Restore the base view before capturing or updating a setup.");
  }

  if (!state.names.empty()) {
    if (ImGui::BeginCombo("Saved setup", selectedRenderSetupName_.c_str())) {
      for (size_t index = 0; index < state.names.size(); ++index) {
        const auto &name = state.names[index];
        const bool selected = name == selectedRenderSetupName_;
        ImGui::PushID(static_cast<int>(index));
        if (selectableAssetName("##setup", SingleLineDisplayText(name), selected)) {
          selectedRenderSetupName_ = name;
        }
        if (selected) {
          ImGui::SetItemDefaultFocus();
        }
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    ImGui::BeginDisabled(selectedRenderSetupName_ == state.activeName);
    if (ImGui::Button("Activate")) {
      queue(RenderSetupAction::Activate, selectedRenderSetupName_);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(previewActive);
    if (ImGui::Button("Update from current view")) {
      queue(RenderSetupAction::Update, selectedRenderSetupName_);
    }
    ImGui::EndDisabled();
    ShowItemTooltip("Deactivate the preview before updating a setup.",
                    previewActive ? ImGuiHoveredFlags_AllowWhenDisabled : 0);
  }

  ImGui::BeginDisabled(previewActive);
  ImGui::InputText("Setup name", &renderSetupNameInput_);
  const std::string name = TrimAscii(renderSetupNameInput_);
  const bool uniqueName = !name.empty() && !std::ranges::contains(state.names, name);
  ImGui::BeginDisabled(!uniqueName);
  if (ImGui::Button("Capture current view")) {
    queue(RenderSetupAction::Capture, name);
  }
  ImGui::EndDisabled();
  if (!name.empty() && !uniqueName) {
    ShowItemTooltip("Choose a new name or use Update from current view.",
                    ImGuiHoveredFlags_AllowWhenDisabled);
  }
  if (!state.names.empty()) {
    ImGui::SameLine();
    ImGui::BeginDisabled(!uniqueName);
    if (ImGui::Button("Rename")) {
      queue(RenderSetupAction::Rename, selectedRenderSetupName_, name);
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Rename the selected setup to the name entered above.");
    ImGui::SameLine();
    if (ImGui::Button("Delete")) {
      queue(RenderSetupAction::Delete, selectedRenderSetupName_);
    }
  }
  ImGui::EndDisabled();

  ImGui::InputText("Sidecar file", &renderSetupPathInput_);
  const std::string path = TrimAscii(renderSetupPathInput_);
  ImGui::BeginDisabled(path.empty());
  ImGui::BeginDisabled(previewActive);
  if (ImGui::Button("Open")) {
    queue(RenderSetupAction::Open, {}, {}, path);
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Save")) {
    queue(RenderSetupAction::Save, {}, {}, path);
  }
  ImGui::EndDisabled();
  ImGui::TreePop();
}

std::string_view GuiManager::ifcSourceLabel(std::string_view scopedSourceId) const {
  const auto identity = container::geometry::ifc::SplitIfcFederationSourceId(scopedSourceId);
  if (!identity) return {};
  const auto source = std::ranges::find(ifcSourcesUiState_.rows, identity->sourceKey, &IfcSourcesUiRow::key);
  return source != ifcSourcesUiState_.rows.end() && !source->name.empty()
             ? std::string_view(source->name) : identity->sourceKey;
}

void GuiManager::drawBimSpatialHierarchy(const BimInspectionState &inspection,
                                         bool openRequested) {
  using renderer::BimSpatialHierarchy;
  using renderer::BimSpatialHierarchyRows;
  const auto *hierarchy = inspection.spatialHierarchy;
  if (!hierarchy || hierarchy->nodes().empty()) {
    bimSpatialHierarchyRows_.refresh(nullptr, 0, {});
    bimSpatialHierarchySearch_.clear();
    return;
  }
  if (openRequested) ImGui::SetNextItemOpen(true);
  if (!ImGui::TreeNode("BIM Hierarchy")) return;

  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputTextWithHint("##BimHierarchySearch", "Find by name, IFC type or source ID",
                           &bimSpatialHierarchySearch_);
  bimSpatialHierarchyRows_.refresh(hierarchy, inspection.metadataRevision,
                                  bimSpatialHierarchySearch_);
  const auto selected = inspection.hasSelection
      ? hierarchy->nodeForObject(inspection.selectedObjectIndex)
      : BimSpatialHierarchy::kInvalid;
  ImGui::BeginDisabled(selected == BimSpatialHierarchy::kInvalid);
  const bool reveal = ImGui::SmallButton("Reveal selected");
  ImGui::EndDisabled();
  if (reveal && selected != BimSpatialHierarchy::kInvalid) {
    bimSpatialHierarchySearch_.clear();
    bimSpatialHierarchyRows_.reveal(selected);
    bimSpatialHierarchyRows_.refresh(hierarchy, inspection.metadataRevision, {});
  }

  const auto rows = bimSpatialHierarchyRows_.rows();
  const auto nodes = hierarchy->nodes();
  if (rows.empty()) {
    ImGui::TextDisabled("No matching elements");
  } else if (ImGui::BeginTable(
                 "BimHierarchyTable", 3,
                 ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                     ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV,
                 ImVec2(0, 340))) {
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("IFC type", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    const auto &style = ImGui::GetStyle();
    const float focusWidth = ImGui::CalcTextSize("Focus").x +
                             2.0f * (style.FramePadding.x + style.CellPadding.x);
    ImGui::TableSetupColumn(
        "Focus", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize,
        focusWidth);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();

    const auto rowCount = static_cast<int>(std::min<size_t>(
        rows.size(), static_cast<size_t>(std::numeric_limits<int>::max())));
    const float rowHeight = ImGui::GetFrameHeight() + 2.0f * ImGui::GetStyle().CellPadding.y;
    ImGuiListClipper clipper;
    clipper.Begin(rowCount, rowHeight);
    int revealRow = -1;
    if (reveal) {
      const auto target = std::ranges::find(rows, selected, &BimSpatialHierarchyRows::Row::nodeIndex);
      if (target != rows.end() && target - rows.begin() < rowCount) {
        revealRow = static_cast<int>(target - rows.begin());
        clipper.IncludeItemByIndex(revealRow);
      }
    }
    ImGui::PushID("BimHierarchyRows");
    ImGui::PushID(static_cast<int>(inspection.metadataRevision));
    ImGui::PushID(static_cast<int>(inspection.metadataRevision >> 32));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto &row = rows[static_cast<size_t>(i)];
        const auto &node = nodes[row.nodeIndex];
        const auto sourceLabel = node.sourceGroup ? ifcSourceLabel(node.sourceId) : std::string_view{};
        const auto label = SingleLineDisplayText(sourceLabel.empty() ? node.label : sourceLabel);
        const bool selectable = inspection.selectObject && node.objectIndex != BimSpatialHierarchy::kInvalid;
        ImGui::PushID(static_cast<int>(row.nodeIndex));
        ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
        ImGui::TableNextColumn();
        const auto indent = static_cast<float>(std::min(row.depth, 12u)) * ImGui::GetStyle().IndentSpacing;
        if (indent > 0) ImGui::Indent(indent);

        ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow |
                                   ImGuiTreeNodeFlags_NoTreePushOnOpen |
                                   ImGuiTreeNodeFlags_SpanAvailWidth |
                                   ImGuiTreeNodeFlags_FramePadding;
        if (!row.hasChildren) flags |= ImGuiTreeNodeFlags_Leaf;
        if (row.nodeIndex == selected) flags |= ImGuiTreeNodeFlags_Selected;
        ImGui::SetNextItemOpen(row.expanded, ImGuiCond_Always);
        const bool open = ImGui::TreeNodeEx("##BimHierarchyNode", flags, "%s", label.c_str());
        if (row.hasChildren && open != row.expanded && bimSpatialHierarchySearch_.empty())
          bimSpatialHierarchyRows_.setExpanded(row.nodeIndex, open);
        if (selectable && ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen())
          inspection.selectObject(node.objectIndex);
        if (i == revealRow) ImGui::SetScrollHereY(0.5f);
        if (ImGui::BeginItemTooltip()) {
          ImGui::TextUnformatted(label.c_str());
          if (!node.type.empty())
            DrawSingleLineBimText(node.type);
          if (!node.sourceId.empty() && !node.sourceGroup)
            DrawSingleLineBimText(BimDisplayedSourceId(node.sourceId));
          if (!node.type.empty() && node.objectIndex == BimSpatialHierarchy::kInvalid)
            ImGui::TextDisabled("No drawable geometry");
          ImGui::EndTooltip();
        }
        if (indent > 0) ImGui::Unindent(indent);
        ImGui::TableNextColumn();
        DrawSingleLineBimText(node.type);
        ImGui::TableNextColumn();
        if (inspection.focusObject && node.objectIndex != BimSpatialHierarchy::kInvalid &&
            ImGui::SmallButton("Focus"))
          inspection.focusObject(node.objectIndex);
        ImGui::PopID();
      }
    }
    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();
    ImGui::EndTable();
  }
  ImGui::TreePop();
}

void GuiManager::drawBimElementBrowser(const BimInspectionState &inspection,
                                       bool focusSearch) {
  const void *source = BimElementMetadataSource(inspection);
  if (focusSearch) ImGui::SetNextItemOpen(true);
  if (!inspection.hasScene || !ImGui::TreeNode("BIM Elements")) {
    bimElementSearchCache_.invalidateIfStale(
        source, inspection.metadataRevision, inspection.elements);
    return;
  }
  ImGui::TextUnformatted("Find BIM element");
  if (focusSearch) {
    ImGui::SetKeyboardFocusHere();
    ImGui::SetNavCursorVisible(true);
  }
  ImGui::SetNextItemWidth(-FLT_MIN);
  int resultMove = 0;
  const bool confirmResult = ImGui::InputTextWithHint(
      "##BimElementSearch", "Name, type, GUID or storey",
      &bimElementSearch_, ImGuiInputTextFlags_EnterReturnsTrue |
                              ImGuiInputTextFlags_AutoSelectAll |
                              ImGuiInputTextFlags_CallbackHistory,
      [](ImGuiInputTextCallbackData *event) {
        *static_cast<int *>(event->UserData) =
            event->EventKey == ImGuiKey_UpArrow ? -1 : 1;
        return 0;
      }, &resultMove);
  ScrollBimInputIntoViewOnFocusRequest();
  const bool navigatingResults = ImGui::IsItemActive() || confirmResult;
  const bool newMetadata = bimElementSearchCache_.refresh(
      source, inspection.metadataRevision, inspection.elements);
  const auto lastMatchBuild = bimElementSearchCache_.matchBuildCount();
  const auto matches = bimElementSearchCache_.matches(bimElementSearch_);
  const bool newResults = newMetadata ||
      bimElementSearchCache_.matchBuildCount() != lastMatchBuild;
  if (newResults || matches.empty()) bimElementSearchResult_ = 0;
  const auto elementLabel = [&](const auto &element, bool preferName) {
    std::string_view label = preferName ? element.displayName : std::string_view{};
    if (label.empty()) label = element.guid;
    if (label.empty()) label = BimDisplayedSourceId(element.sourceId);
    std::string result = label.empty() ? "Object " + std::to_string(element.objectIndex)
                                       : SingleLineDisplayText(label);
    if (inspection.federated) {
      const auto source = ifcSourceLabel(element.sourceId);
      if (!source.empty()) result = SingleLineDisplayText(source) + " / " + result;
    }
    return result;
  };
  const auto canSelectElement = [&](const auto &element) {
    return inspection.selectObject &&
           element.objectIndex != std::numeric_limits<uint32_t>::max();
  };
  ImGui::Text("%zu / %zu elements", matches.size(), inspection.elements.size());
  if (matches.empty()) {
    ImGui::TextDisabled("No matching elements");
  } else if (navigatingResults) {
    if (resultMove < 0 && bimElementSearchResult_ > 0) {
      --bimElementSearchResult_;
    } else if (resultMove > 0 && bimElementSearchResult_ + 1 < matches.size()) {
      ++bimElementSearchResult_;
    }
    const auto &element = inspection.elements[matches[bimElementSearchResult_]];
    const std::string label = elementLabel(element, true);
    ImGui::TextWrapped("Result %zu of %zu: %s", bimElementSearchResult_ + 1,
                       matches.size(), label.c_str());
    if (canSelectElement(element)) {
      ImGui::TextDisabled("Up / Down to browse, Enter to select");
      if (confirmResult) {
        inspection.selectObject(element.objectIndex);
        statusMessage_ = "Selected BIM element " + label;
      }
    } else {
      ImGui::TextDisabled("Selection is unavailable for this result");
    }
  }
  if (ImGui::BeginTable("BimElementsTable", 7,
                        ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                            ImGuiTableFlags_Resizable |
                            ImGuiTableFlags_SizingFixedFit |
                            ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX,
                        ImVec2(0.0f, 300.0f), 1300.0f)) {
    ImGui::TableSetupColumn("Identity", ImGuiTableColumnFlags_WidthFixed, 220.0f);
    ImGui::TableSetupColumn("Focus", ImGuiTableColumnFlags_WidthFixed, 65.0f);
    ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 140.0f);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 240.0f);
    ImGui::TableSetupColumn("Storey", ImGuiTableColumnFlags_WidthFixed, 160.0f);
    ImGui::TableSetupColumn("Material", ImGuiTableColumnFlags_WidthFixed, 180.0f);
    ImGui::TableSetupColumn("Source ID", ImGuiTableColumnFlags_WidthFixed, 160.0f);
    ImGui::TableSetupScrollFreeze(2, 1);
    ImGui::TableHeadersRow();
    // Table headers scope their IDs by column index. Keep row controls in a
    // separate namespace, including Focus on original metadata row one.
    ImGui::PushID("BimElementRows");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(std::min<size_t>(
        matches.size(), static_cast<size_t>(std::numeric_limits<int>::max()))),
        ImGui::GetFrameHeight() + ImGui::GetStyle().CellPadding.y * 2.0f);
    const bool followResult = navigatingResults && !matches.empty() &&
                              (newResults || resultMove != 0) &&
                              bimElementSearchResult_ < static_cast<size_t>(
                                  std::numeric_limits<int>::max());
    if (followResult)
      clipper.IncludeItemByIndex(static_cast<int>(bimElementSearchResult_));
    while (clipper.Step()) {
      for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const auto &element = inspection.elements[matches[static_cast<size_t>(row)]];
        ImGui::PushID(static_cast<int>(matches[static_cast<size_t>(row)]));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool valid = element.objectIndex != std::numeric_limits<uint32_t>::max();
        const std::string identity = elementLabel(element, false);
        const bool currentResult = navigatingResults &&
                                   static_cast<size_t>(row) == bimElementSearchResult_;
        if (currentResult)
          ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                               ImGui::GetColorU32(ImGuiCol_Header));
        ImGui::BeginDisabled(!canSelectElement(element));
        if (selectableAssetName(
                "##BimElementIdentity", identity,
                inspection.hasSelection &&
                    inspection.selectedObjectIndex == element.objectIndex,
                ImGuiSelectableFlags_None, ImGui::GetFrameHeight()))
          inspection.selectObject(element.objectIndex);
        ImGui::EndDisabled();
        if (followResult && currentResult) ImGui::SetScrollHereY(0.5f);
        ShowItemTooltip(identity);
        ImGui::TableNextColumn();
        ImGui::BeginDisabled(!valid || !inspection.focusObject);
        if (ImGui::Button("Focus")) inspection.focusObject(element.objectIndex);
        ImGui::EndDisabled();
        ImGui::TableNextColumn();
        DrawSingleLineBimText(element.type);
        ImGui::TableNextColumn();
        DrawSingleLineBimText(element.displayName);
        ImGui::TableNextColumn();
        DrawSingleLineBimText(element.storeyName);
        ImGui::TableNextColumn();
        DrawSingleLineBimText(element.materialName);
        ImGui::TableNextColumn();
        DrawSingleLineBimText(BimDisplayedSourceId(element.sourceId));
        ImGui::PopID();
      }
    }
    ImGui::PopID();
    ImGui::EndTable();
  }
  ImGui::TreePop();
}

void GuiManager::drawBimHardClashPanel(const BimInspectionState &inspection) {
  if (!ImGui::TreeNode("Hard Clashes and Clearance###Hard Clashes")) {
    return;
  }

  const auto findSet = [&](uint32_t id) -> const BimSelectionSetState * {
    const auto set = std::ranges::find(bimSelectionSets_, id,
                                       &BimSelectionSetState::id);
    if (set == bimSelectionSets_.end() || set->sourceScope != BimSelectionSetScope(inspection)) {
      return nullptr;
    }
    return &*set;
  };
  const auto drawGroup = [&](const char *label, BimHardClashGroupChoice &choice) {
    const auto *category = std::get_if<std::string>(&choice);
    const auto *setId = std::get_if<uint32_t>(&choice);
    const auto *set = setId ? findSet(*setId) : nullptr;
    if ((category && !std::ranges::contains(inspection.elementTypes, *category)) ||
        (setId && !set)) {
      choice = std::monostate{};
    }

    std::string preview = "Choose a category or selection set";
    if (const auto *type = std::get_if<std::string>(&choice)) {
      preview = *type;
    } else if (set) {
      preview = set->label + " (" + std::to_string(set->members.size()) + ")";
    }
    if (!ImGui::BeginCombo(label, preview.c_str())) {
      return;
    }
    if (!inspection.elementTypes.empty()) {
      ImGui::SeparatorText("Categories");
      ImGui::PushID("Categories");
      for (size_t i = 0; i < inspection.elementTypes.size(); ++i) {
        const std::string &type = inspection.elementTypes[i];
        const auto *selectedType = std::get_if<std::string>(&choice);
        const bool selected = selectedType && *selectedType == type;
        ImGui::PushID(static_cast<int>(i));
        if (selectableAssetName("##category", SingleLineDisplayText(type),
                                selected)) {
          choice = type;
        }
        if (selected) {
          ImGui::SetItemDefaultFocus();
        }
        ImGui::PopID();
      }
      ImGui::PopID();
    }
    if (!bimSelectionSets_.empty()) {
      ImGui::SeparatorText("Saved selection sets");
      ImGui::PushID("Selection sets");
      for (const BimSelectionSetState &option : bimSelectionSets_) {
        if (option.sourceScope != BimSelectionSetScope(inspection)) {
          continue;
        }
        const auto *selectedId = std::get_if<uint32_t>(&choice);
        const bool selected = selectedId && *selectedId == option.id;
        ImGui::PushID(static_cast<int>(option.id));
        ImGui::BeginDisabled(option.members.empty());
        if (selectableAssetName("##set", SingleLineDisplayText(option.label),
                                selected)) {
          choice = option.id;
        }
        ImGui::EndDisabled();
        if (selected) {
          ImGui::SetItemDefaultFocus();
        }
        ShowItemTooltip(option.members.empty() ? "This selection set is empty"
                                              : option.label,
                        ImGuiHoveredFlags_AllowWhenDisabled);
        ImGui::PopID();
      }
      ImGui::PopID();
    }
    ImGui::EndCombo();
  };
  const bool running = bimHardClashState_.running;
  ImGui::BeginDisabled(running);
  int mode = bimHardClashClearanceMode_ ? 1 : 0;
  if (ImGui::Combo("Analysis", &mode, "Hard clash\0Clearance\0"))
    bimHardClashClearanceMode_ = mode == 1;
  if (bimHardClashClearanceMode_) {
    ImGui::TextUnformatted("Minimum clearance (mm)");
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputDouble("##MinimumClearanceMm", &bimHardClashMinimumClearanceMm_, 0.0, 0.0, "%.6g");
  }
  const double clearanceMeters = bimHardClashMinimumClearanceMm_ / 1000.0;
  const bool validClearance = std::isfinite(clearanceMeters) && clearanceMeters > 0.0;
  if (bimHardClashClearanceMode_ && !validClearance)
    ImGui::TextWrapped("Enter a positive clearance in millimetres.");
  drawGroup("Group A", bimHardClashFirstGroup_);
  drawGroup("Group B", bimHardClashSecondGroup_);

  const auto usable = [&](const BimHardClashGroupChoice &choice) {
    if (const auto *id = std::get_if<uint32_t>(&choice)) {
      const auto *set = findSet(*id);
      return set && !set->members.empty();
    }
    return std::holds_alternative<std::string>(choice);
  };
  ImGui::BeginDisabled(!usable(bimHardClashFirstGroup_) ||
                       !usable(bimHardClashSecondGroup_) ||
                       (bimHardClashClearanceMode_ && !validClearance));
  const float runRowWidth = ImGui::GetContentRegionAvail().x;
  const auto currentRequest = [&] {
    const auto snapshot = [&](const BimHardClashGroupChoice &choice)
        -> BimHardClashGroup {
      if (const auto *type = std::get_if<std::string>(&choice)) {
        return {*type};
      }
      const auto *set = findSet(std::get<uint32_t>(choice));
      std::vector<BimHardClashElementRef> refs;
      refs.reserve(set->members.size());
      for (const auto &member : set->members) {
        refs.push_back({member.snapshot.selectedBimGuid,
                        member.snapshot.selectedBimSourceId,
                        member.snapshot.selectedBimObjectIndex});
      }
      return {std::move(refs)};
    };
    return BimHardClashRunRequest{
        snapshot(bimHardClashFirstGroup_), snapshot(bimHardClashSecondGroup_),
        bimHardClashClearanceMode_ ? std::optional{clearanceMeters} : std::nullopt};
  };
  if (ImGui::Button(bimHardClashClearanceMode_ ? "Run clearance check" : "Run clash check"))
    bimHardClashRunRequest_ = currentRequest();
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##newCoordinationName", "Name for a repeatable check", &coordinationNewName_);
  ImGui::BeginDisabled(coordinationNewName_.empty());
  if (ImGui::Button("Save named check")) {
    coordinationCommand_ = BimCoordinationCommand{.action = BimCoordinationCommand::Action::Create,
        .expected = coordinationChecks_, .name = coordinationNewName_, .groups = currentRequest()};
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (ImGui::Button("Coordination checks")) openBimCoordination();
  if (running) {
    const auto &style = ImGui::GetStyle();
    if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + ImGui::CalcTextSize("Cancel").x +
        style.FramePadding.x * 2.0f <= runRowWidth)
      ImGui::SameLine();
    if (ImGui::Button("Cancel")) {
      bimHardClashCancelRequest_ = true;
    }
  }

  const auto &state = bimHardClashState_;
  const bool clearanceResults = state.minimumClearanceMeters.has_value();
  if (clearanceResults)
    ImGui::TextWrapped("Clearance threshold  %.6g mm", *state.minimumClearanceMeters * 1000.0);
  if (!state.status.empty()) {
    ImGui::TextWrapped("%s", state.status.c_str());
  }
  if (state.pairLimitReached) {
    ImGui::TextWrapped("The pair limit was reached. Results are partial.");
  }
  if (!state.status.empty() && !running) {
    ImGui::Text("Checked pairs %zu", state.scannedPairs);
    ImGui::Text("Skipped elements %zu", state.invalidElements);
    ImGui::Text(clearanceResults ? "Failed distance checks %zu" : "Failed intersections %zu", state.failedPairs);
    ImGui::Text(clearanceResults ? "Clearance violations %zu" : "Clashes %zu", state.rows.size());
  }

  const bool showRelation = clearanceResults && ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 25.0f;
  if (!state.rows.empty() && ImGui::BeginTable(
          clearanceResults ? "BimClearanceResults" : "BimHardClashResults", showRelation ? 4 : 3,
          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
              ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY,
          ImVec2(0.0f, 180.0f))) {
    ImGui::TableSetupColumn("Element A");
    ImGui::TableSetupColumn("Element B");
    ImGui::TableSetupColumn(clearanceResults ? "Gap (mm)" : "Overlap (m\xC2\xB3)", ImGuiTableColumnFlags_WidthFixed);
    if (showRelation) ImGui::TableSetupColumn("Relation", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGui::PushID("ClashRows");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(state.rows.size()));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto rowIndex = static_cast<size_t>(i);
        const auto &row = state.rows[rowIndex];
        ImGui::PushID(i);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const std::string firstLabel = SingleLineDisplayText(row.firstId);
        if (selectableAssetName("##first", firstLabel,
                                bimHardClashSelectedRow_ == rowIndex,
                                ImGuiSelectableFlags_SpanAllColumns)) {
          bimHardClashSelectedRow_ = rowIndex;
          bimHardClashSelectRequest_ = rowIndex;
          bimLayerVisibilityState_.clashLayerVisible = true;
        }
        ShowItemTooltip(row.firstId);
        ImGui::TableNextColumn();
        DrawSingleLineBimText(row.secondId);
        ImGui::TableNextColumn();
        if (!clearanceResults)
          ImGui::Text("%.6g", row.overlapM3);
        else if (row.clearanceMeters)
          ImGui::Text("%.6g", *row.clearanceMeters * 1000.0);
        else
          ImGui::TextDisabled("Unavailable");
        if (showRelation) {
          ImGui::TableNextColumn();
          DrawSingleLineBimText(row.clearanceRelation);
        }
        ImGui::PopID();
      }
    }
    ImGui::PopID();
    ImGui::EndTable();
  }
  if (!state.rows.empty()) {
    if (clearanceResults && bimHardClashSelectedRow_) {
      const auto &row = state.rows[*bimHardClashSelectedRow_];
      ImGui::TextWrapped("A  %s", row.firstId.c_str());
      ImGui::TextWrapped("B  %s", row.secondId.c_str());
      if (row.clearanceMeters)
        ImGui::TextWrapped("%.6g mm free clearance  |  %s", *row.clearanceMeters * 1000.0, row.clearanceRelation.c_str());
      if (ImGui::Button("Go to gap")) {
        bimHardClashSelectRequest_ = bimHardClashSelectedRow_;
        bimLayerVisibilityState_.clashLayerVisible = true;
      }
    }
    ImGui::InputText("BCF viewpoint file", &bcfViewpointPath_);
    const std::string path = TrimAscii(bcfViewpointPath_);
    ImGui::BeginDisabled(!bimHardClashSelectedRow_ || path.empty());
    if (ImGui::Button("Save BCF viewpoint")) {
      bimHardClashSaveViewpointRequest_ =
          BimHardClashSaveViewpointRequest{*bimHardClashSelectedRow_, path};
    }
    ImGui::EndDisabled();
  }
  if (!state.skipped.empty() && ImGui::TreeNode("Skipped elements")) {
    if (ImGui::BeginTable("BimHardClashSkipped", 2,
                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY,
                          ImVec2(0.0f, 140.0f))) {
      ImGui::TableSetupColumn("Element ID");
      ImGui::TableSetupColumn("Reason");
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(state.skipped.size()));
      while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
          const auto &row = state.skipped[static_cast<size_t>(i)];
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          DrawSingleLineBimText(row.id);
          ImGui::TableNextColumn();
          DrawSingleLineBimText(row.reason);
        }
      }
      ImGui::EndTable();
    }
    ImGui::TreePop();
  }
  ImGui::TreePop();
}

void GuiManager::setBimHardClashState(BimHardClashUiState state) {
  if (bimHardClashSelectedRow_) {
    const size_t index = *bimHardClashSelectedRow_;
    if (index >= state.rows.size() ||
        index >= bimHardClashState_.rows.size() ||
        state.minimumClearanceMeters != bimHardClashState_.minimumClearanceMeters ||
        state.rows[index].firstObjectIndex !=
            bimHardClashState_.rows[index].firstObjectIndex ||
        state.rows[index].secondObjectIndex !=
            bimHardClashState_.rows[index].secondObjectIndex) {
      bimHardClashSelectedRow_.reset();
      bimHardClashSelectRequest_.reset();
      bimHardClashSaveViewpointRequest_.reset();
    }
  }
  bimHardClashState_ = std::move(state);
}

void GuiManager::drawBimClearanceOverlay(const GuiPanelBounds &clipBounds, const glm::mat4 &viewProjection,
                                        const glm::vec3 &first, const glm::vec3 &second,
                                        double clearanceMeters, const char *relation) const {
  const double clearanceMm = clearanceMeters * 1000.0;
  if (!std::isfinite(clearanceMm) || clearanceMm < 0.0 ||
      !(clipBounds.size.x > 0.0f && clipBounds.size.y > 0.0f))
    return;

  auto *viewport = ImGui::GetMainViewport();
  const glm::dmat4 projection(viewProjection);
  const glm::dvec2 viewportSize(viewport->Size.x, viewport->Size.y);
  const glm::dvec2 viewportOrigin(viewport->Pos.x, viewport->Pos.y);
  const glm::dvec2 lower(clipBounds.position), upper = lower + glm::dvec2(clipBounds.size);
  const auto segment = renderer::ProjectMeasurementSegment(projection, viewportSize, first, second);
  if (!segment) return;

  // The camera projects across the whole viewport, including docks. Clip the
  // projected segment again so the callout stays on its visible portion.
  const glm::dvec2 start = viewportOrigin + (*segment)[0].screenPixels;
  const glm::dvec2 delta = (*segment)[1].screenPixels - (*segment)[0].screenPixels;
  double begin = 0.0, end = 1.0;
  for (int axis = 0; axis < 2; ++axis) {
    if (delta[axis] == 0.0) {
      if (start[axis] < lower[axis] || start[axis] > upper[axis]) return;
      continue;
    }
    const double t1 = (lower[axis] - start[axis]) / delta[axis];
    const double t2 = (upper[axis] - start[axis]) / delta[axis];
    begin = std::max(begin, std::min(t1, t2));
    end = std::min(end, std::max(t1, t2));
    if (begin > end) return;
  }

  const auto pixel = [](glm::dvec2 position) {
    return ImVec2(static_cast<float>(position.x), static_cast<float>(position.y));
  };
  const auto a = pixel(start + begin * delta);
  const auto b = pixel(start + end * delta);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  constexpr ImU32 outline = IM_COL32(12, 19, 29, 245);
  constexpr ImU32 interval = IM_COL32(187, 235, 255, 255);
  constexpr ImU32 firstColor = IM_COL32(87, 221, 242, 255);
  constexpr ImU32 secondColor = IM_COL32(255, 197, 111, 255);
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(pixel(lower), pixel(upper), true);
  if (a.x != b.x || a.y != b.y) {
    draw->AddLine(a, b, outline, 5.0f * dpi);
    draw->AddLine(a, b, interval, 2.0f * dpi);
  }
  if (const auto point = renderer::ProjectMeasurementPoint(projection, viewportSize, first)) {
    const auto center = pixel(viewportOrigin + point->screenPixels);
    draw->AddCircle(center, 6.5f * dpi, outline, 0, 4.0f * dpi);
    draw->AddCircle(center, 6.5f * dpi, firstColor, 0, 2.0f * dpi);
  }
  if (const auto point = renderer::ProjectMeasurementPoint(projection, viewportSize, second)) {
    const auto center = pixel(viewportOrigin + point->screenPixels);
    const auto diamond = [&](float radius, ImU32 color) {
      draw->AddQuadFilled({center.x, center.y - radius}, {center.x + radius, center.y},
                          {center.x, center.y + radius}, {center.x - radius, center.y}, color);
    };
    diamond(5.5f * dpi, outline);
    diamond(4.0f * dpi, secondColor);
  }

  const std::string_view relationName = relation ? relation : "";
  const auto text = relationName.empty() || relationName == "Gap"
      ? std::format("Gap {:.6g} mm", clearanceMm)
      : std::format("{:.6g} mm free clearance  |  {}", clearanceMm, relationName);
  const auto size = ImGui::CalcTextSize(text.c_str());
  const ImVec2 padding(6.0f * dpi, 3.0f * dpi);
  const ImVec2 boxSize(size.x + 2.0f * padding.x, size.y + 2.0f * padding.y);
  if (boxSize.x <= clipBounds.size.x && boxSize.y <= clipBounds.size.y) {
    const auto anchor = glm::clamp(glm::dvec2((a.x + b.x - boxSize.x) * 0.5f,
                                            (a.y + b.y) * 0.5f + 10.0f * dpi),
                                   lower, upper - glm::dvec2(boxSize.x, boxSize.y));
    draw->AddRectFilled(pixel(anchor), pixel(anchor + glm::dvec2(boxSize.x, boxSize.y)), outline, 4.0f * dpi);
    draw->AddText(pixel(anchor + glm::dvec2(padding.x, padding.y)), interval, text.c_str());
  }
  draw->PopClipRect();
}

namespace {

void FitSunHoursGrid(container::renderer::BimSunHoursSettings &settings,
                     const container::renderer::BimElementBounds &bounds) {
  settings.minX = bounds.min.x;
  settings.maxX = bounds.max.x;
  settings.minZ = bounds.min.z;
  settings.maxZ = bounds.max.z;
  settings.elevation = bounds.min.y;
  if (settings.minX == settings.maxX) {
    settings.minX -= 0.5;
    settings.maxX += 0.5;
  }
  if (settings.minZ == settings.maxZ) {
    settings.minZ -= 0.5;
    settings.maxZ += 0.5;
  }
}

ImU32 SunHoursColor(double hours, double windowHours) {
  const auto color = container::renderer::BimSunHoursColor(hours, windowHours);
  return ImGui::ColorConvertFloat4ToU32(ImVec4(color.r, color.g, color.b, 1.0f));
}

void DrawSunHoursHeatmap(const container::renderer::BimSunHoursResult &result,
                         std::optional<size_t> &selectedCell) {
  const auto &settings = result.settings;
  const double windowHours = (settings.endMinute - settings.startMinute) / 60.0;
  const float width = std::max(1.0f, std::min(ImGui::GetContentRegionAvail().x, 440.0f));
  const float height = std::clamp(width * settings.rows / settings.columns, 128.0f, 264.0f);
  const float cellWidth = width / settings.columns;
  const float cellHeight = height / settings.rows;
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const bool clicked = ImGui::InvisibleButton("##SunHoursHeatmap", ImVec2(width, height));
  auto *draw = ImGui::GetWindowDrawList();
  const auto cellCorners = [&](size_t index) {
    const size_t column = index % settings.columns;
    const size_t screenRow = settings.rows - 1 - index / settings.columns;
    return std::array{
        ImVec2(origin.x + column * cellWidth, origin.y + screenRow * cellHeight),
        ImVec2(origin.x + (column + 1) * cellWidth,
               origin.y + (screenRow + 1) * cellHeight)};
  };
  if (ImGui::IsItemVisible()) {
    for (size_t i = 0; i < result.hours.size(); ++i) {
      const auto corners = cellCorners(i);
      draw->AddRectFilled(corners[0], corners[1], SunHoursColor(result.hours[i], windowHours));
    }
  }
  const auto outline = [&](size_t index) {
    const auto corners = cellCorners(index);
    draw->AddRect(corners[0], corners[1], IM_COL32(0, 0, 0, 255), 0.0f, 0, 3.0f);
    draw->AddRect(corners[0], corners[1], IM_COL32(255, 255, 255, 255));
  };
  if (ImGui::IsItemHovered() || clicked) {
    const ImVec2 mouse = ImGui::GetMousePos();
    const auto column = static_cast<size_t>(std::clamp(
        (mouse.x - origin.x) / cellWidth, 0.0f, float(settings.columns - 1)));
    const auto screenRow = static_cast<size_t>(std::clamp(
        (mouse.y - origin.y) / cellHeight, 0.0f, float(settings.rows - 1)));
    const size_t row = settings.rows - 1 - screenRow;
    const size_t index = row * settings.columns + column;
    if (clicked) {
      selectedCell = index;
    }
    outline(index);
    if (ImGui::BeginTooltip()) {
      const auto center = container::renderer::BimSunHoursCellCenter(settings, index);
      ImGui::Text("%.6g h at X %.9g, Y %.9g, Z %.9g", result.hours[index],
                  center.x, center.y, center.z);
      ImGui::EndTooltip();
    }
  }
  if (selectedCell && ImGui::IsItemVisible()) {
    outline(*selectedCell);
  }

  constexpr int segments = 24;
  constexpr float legendHeight = 12.0f;
  const ImVec2 legend = ImGui::GetCursorScreenPos();
  for (int i = 0; i < segments; ++i) {
    const float x0 = legend.x + width * i / segments;
    const float x1 = legend.x + width * (i + 1) / segments;
    const auto low = SunHoursColor(windowHours * i / segments, windowHours);
    const auto high = SunHoursColor(windowHours * (i + 1) / segments, windowHours);
    draw->AddRectFilledMultiColor(ImVec2(x0, legend.y),
                                  ImVec2(x1, legend.y + legendHeight),
                                  low, high, high, low);
  }
  ImGui::Dummy(ImVec2(width, legendHeight));
  std::array<char, 32> endLabel{};
  std::snprintf(endLabel.data(), endLabel.size(), "%.3g h", windowHours);
  const float endLabelX = ImGui::GetCursorPosX() + width - ImGui::CalcTextSize(endLabel.data()).x;
  ImGui::TextUnformatted("0 h");
  ImGui::SameLine(endLabelX);
  ImGui::TextUnformatted(endLabel.data());
  ImGui::TextDisabled("Plan view (+X right, +Z up)");
}

} // namespace

void GuiManager::drawBimSunHoursPanel(const BimInspectionState &inspection) {
  if (!ImGui::TreeNode("Sun Hours")) {
    return;
  }
  const auto &bounds = inspection.sunHoursModelBounds;
  if (!bimSunHoursDraft_) {
    auto &settings = bimSunHoursDraft_.emplace();
    const auto &skySolar = skyDraft_.atmosphere.localSun;
    if (container::renderer::validSolarTime(skySolar)) {
      settings.solar = skySolar;
    }
    if (bounds.valid) {
      FitSunHoursGrid(settings, bounds);
    }
  }
  auto &draft = *bimSunHoursDraft_;
  const auto &state = bimSunHoursState_;
  ImGui::BeginDisabled(state.running);
  ImGui::SeparatorText("Location and time");
  ImGui::InputFloat("Latitude (deg)", &draft.solar.latitudeDegrees, 0, 0, "%.5f");
  ImGui::InputFloat("Longitude (deg)", &draft.solar.longitudeDegrees, 0, 0, "%.5f");
  ImGui::InputDouble("Model north (deg)", &draft.northDegrees, 0, 0, "%.6g");
  ImGui::SetItemTooltip("Positive angles rotate north from world +Z toward +X.");
  int date[]{draft.solar.year, draft.solar.month, draft.solar.day};
  if (ImGui::InputInt3("Local date (Y/M/D)", date)) {
    draft.solar.year = date[0];
    draft.solar.month = date[1];
    draft.solar.day = date[2];
  }
  ImGui::InputInt("UTC offset (minutes)", &draft.solar.utcOffsetMinutes);
  const auto drawMinute = [](const char *label, uint32_t &minute) {
    ImGui::InputScalar(label, ImGuiDataType_U32, &minute);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%02u:%02u local time, from 0 to 1440 minutes after midnight",
                        minute / 60, minute % 60);
    }
  };
  drawMinute("Local start (minutes)", draft.startMinute);
  drawMinute("Local end (minutes)", draft.endMinute);
  ImGui::InputScalar("Sample interval (minutes)", ImGuiDataType_U32, &draft.stepMinutes);

  ImGui::SeparatorText("Study grid");
  ImGui::TextDisabled("Coordinates in world units");
  ImGui::BeginDisabled(!bounds.valid);
  if (ImGui::Button("Fit grid to BIM model")) {
    FitSunHoursGrid(draft, bounds);
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("Fit X and Z to the model bounds and set elevation to its lowest point.");
  double minimum[]{draft.minX, draft.minZ};
  if (ImGui::InputScalarN("Minimum X/Z", ImGuiDataType_Double, minimum, 2,
                          nullptr, nullptr, "%.9g")) {
    draft.minX = minimum[0];
    draft.minZ = minimum[1];
  }
  double maximum[]{draft.maxX, draft.maxZ};
  if (ImGui::InputScalarN("Maximum X/Z", ImGuiDataType_Double, maximum, 2,
                          nullptr, nullptr, "%.9g")) {
    draft.maxX = maximum[0];
    draft.maxZ = maximum[1];
  }
  ImGui::InputDouble("Elevation Y", &draft.elevation, 0, 0, "%.9g");
  uint32_t dimensions[]{draft.columns, draft.rows};
  if (ImGui::InputScalarN("Columns / rows", ImGuiDataType_U32, dimensions, 2)) {
    draft.columns = dimensions[0];
    draft.rows = dimensions[1];
  }

  std::string validationError;
  try {
    container::renderer::ValidateBimSunHoursSettings(draft);
  } catch (const std::logic_error &error) {
    validationError = error.what();
  }
  ImGui::BeginDisabled(!validationError.empty());
  if (ImGui::Button("Run sun hours")) {
    bimSunHoursRunRequest_ = draft;
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (state.running) {
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) {
      bimSunHoursCancelRequest_ = true;
    }
  } else if (!validationError.empty()) {
    ImGui::TextWrapped("%s", validationError.c_str());
  }
  if (!state.status.empty()) {
    ImGui::TextWrapped("%s", state.status.c_str());
  }
  if (state.result && !state.result->hours.empty()) {
    const auto &result = *state.result;
    const auto &used = result.settings;
    ImGui::SeparatorText("Direct sun hours");
    ImGui::Checkbox("Show in viewport", &bimSunHoursViewportVisible_);
    DrawSunHoursHeatmap(result, bimSunHoursSelectedCell_);
    if (bimSunHoursSelectedCell_) {
      const size_t index = *bimSunHoursSelectedCell_;
      const auto center = container::renderer::BimSunHoursCellCenter(used, index);
      ImGui::TextWrapped("Selected %.6g h at X %.9g, Y %.9g, Z %.9g",
                         result.hours[index], center.x, center.y, center.z);
    }
    if (ImGui::TreeNode("Study settings used")) {
      ImGui::TextWrapped("%04d-%02d-%02d, UTC offset %+d minutes",
                        used.solar.year, used.solar.month, used.solar.day,
                        used.solar.utcOffsetMinutes);
      ImGui::TextWrapped("Latitude %.8g, longitude %.8g, model north %.9g deg",
                        used.solar.latitudeDegrees, used.solar.longitudeDegrees,
                        used.northDegrees);
      ImGui::TextWrapped("%02u:%02u to %02u:%02u local, sampled every %u minutes",
                        used.startMinute / 60, used.startMinute % 60,
                        used.endMinute / 60, used.endMinute % 60, used.stepMinutes);
      ImGui::TextWrapped("%u by %u cells, Y %.9g", used.columns, used.rows,
                        used.elevation);
      ImGui::TextWrapped("X %.9g to %.9g, Z %.9g to %.9g", used.minX, used.maxX,
                        used.minZ, used.maxZ);
      ImGui::TextWrapped("%zu of %zu samples above the horizon (%.6g h)",
                        result.daylightSampleCount, result.sampleCount,
                        result.daylightHours);
      if (result.skippedTriangles != 0) {
        ImGui::Text("Invalid triangles skipped %zu", result.skippedTriangles);
      }
      ImGui::TreePop();
    }
    ImGui::InputText("CSV file", &bimSunHoursCsvPath_);
    const std::string path = TrimAscii(bimSunHoursCsvPath_);
    ImGui::BeginDisabled(path.empty() || state.running);
    if (ImGui::Button("Export CSV")) {
      bimSunHoursExportRequest_ = path;
    }
    ImGui::EndDisabled();
  }
  ImGui::TreePop();
}

void GuiManager::setBimSunHoursState(BimSunHoursUiState state) {
  if (state.result != bimSunHoursState_.result) {
    bimSunHoursSelectedCell_.reset();
    bimSunHoursExportRequest_.reset();
  }
  bimSunHoursState_ = std::move(state);
}

std::optional<BimMeasurementCapturedPoint>
CaptureBimMeasurementPointFromSelection(
    const BimInspectionState &inspection,
    const BimMeasurementSnapUiState &snapState) {
  return captureBimMeasurementPointFromSelection(inspection, snapState);
}

struct GuiManager::BcfArchiveMergePanel {
  struct Preview {
    std::vector<bcf::BcfArchiveFile> left;
    std::vector<bcf::BcfArchiveFile> right;
    bcf::BcfArchiveMergeResult result;
  };
  struct ExportOutcome {
    std::string error;
    size_t unresolved{};
  };

  std::array<std::string, 2> inputPaths{};
  std::string outputPath;
  std::shared_ptr<const Preview> preview;
  std::vector<std::optional<bcf::BcfMergeSide>> choices;
  std::future<std::shared_ptr<const Preview>> previewJob;
  std::future<ExportOutcome> exportJob;
  std::string error;
  std::string savedPath;
  size_t exportUnresolved{};
};

void GuiManager::openBcfArchiveMerge() {
  bcfArchiveMergeVisible_ = true;
  bcfArchiveMergeFocus_ = true;
}

void GuiManager::drawBcfArchiveMerge() {
  if (!bcfArchiveMerge_ && !bcfArchiveMergeVisible_) return;
  if (!bcfArchiveMerge_)
    bcfArchiveMerge_ = std::make_unique<BcfArchiveMergePanel>();
  auto &panel = *bcfArchiveMerge_;
  const auto isReady = [](const auto &job) {
    return job.valid() &&
           job.wait_for(std::chrono::seconds{0}) == std::future_status::ready;
  };
  if (isReady(panel.previewJob)) {
    try {
      auto preview = panel.previewJob.get();
      panel.choices.resize(preview->result.conflicts.size());
      if (panel.outputPath.empty()) {
        const auto first = container::util::pathFromUtf8(panel.inputPaths[0]);
        panel.outputPath = container::util::pathToUtf8(
            first.parent_path() / "merged-review.bcfzip");
      }
      panel.preview = std::move(preview);
    } catch (const std::exception &error) {
      panel.choices.clear();
      panel.error = error.what();
    }
  }
  if (isReady(panel.exportJob)) {
    try {
      auto outcome = panel.exportJob.get();
      panel.error = std::move(outcome.error);
      panel.exportUnresolved = outcome.unresolved;
      if (panel.error.empty()) {
        panel.savedPath = panel.outputPath;
        statusMessage_ = "Exported merged BCF archive";
      }
    } catch (const std::exception &error) {
      panel.error = error.what();
    }
  }
  if (!bcfArchiveMergeVisible_) return;

  const auto *viewport = ImGui::GetMainViewport();
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGui::SetNextWindowSize(
      {std::min(760.0f * dpi, viewport->WorkSize.x),
       std::min(650.0f * dpi, viewport->WorkSize.y)}, ImGuiCond_FirstUseEver);
  if (std::exchange(bcfArchiveMergeFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin("BCF Archive Merge", &bcfArchiveMergeVisible_)) {
    ImGui::End();
    return;
  }

  const bool busy = panel.previewJob.valid() || panel.exportJob.valid();
  const auto invalidatePreview = [&] {
    panel.preview.reset();
    panel.choices.clear();
    panel.error.clear();
    panel.savedPath.clear();
    panel.exportUnresolved = 0;
  };
  const auto drawInput = [&](const char *label, std::string &path) {
    ImGui::PushID(label);
    ImGui::TextUnformatted(label);
    const auto &style = ImGui::GetStyle();
    const float browseWidth = ImGui::CalcTextSize("Browse…").x +
                              2.0f * style.FramePadding.x;
    ImGui::SetNextItemWidth(-browseWidth - style.ItemSpacing.x);
    if (ImGui::InputText("##archive-path", &path)) invalidatePreview();
    ImGui::SameLine();
    if (ImGui::Button("Browse…")) {
      try {
        if (const auto file = PickNativeBcfArchivePath(
                static_cast<GLFWwindow *>(viewport->PlatformHandle))) {
          path = container::util::pathToUtf8(*file);
          invalidatePreview();
        }
      } catch (const std::exception &error) {
        panel.error = error.what();
      }
    }
    ImGui::PopID();
  };

  ImGui::BeginDisabled(busy);
  drawInput("First archive", panel.inputPaths[0]);
  drawInput("Second archive", panel.inputPaths[1]);
  ImGui::BeginDisabled(panel.inputPaths[0].empty() || panel.inputPaths[1].empty());
  if (ImGui::Button("Preview merge")) {
    invalidatePreview();
    try {
      panel.previewJob = std::async(std::launch::async,
          [paths = panel.inputPaths]() -> std::shared_ptr<const BcfArchiveMergePanel::Preview> {
            const auto load = [](const std::string &path, std::string_view label) {
              std::string error;
              auto files = bcf::LoadBcfArchiveEntries(
                  container::util::pathFromUtf8(path), &error);
              if (!files) throw std::runtime_error(std::string(label) + ". " + error);
              return std::move(*files);
            };
            auto preview = std::make_shared<BcfArchiveMergePanel::Preview>();
            preview->left = load(paths[0], "First archive");
            preview->right = load(paths[1], "Second archive");
            preview->result = bcf::MergeBcfArchiveEntries(preview->left, preview->right);
            preview->result.files.clear();
            return preview;
          });
    } catch (const std::exception &error) {
      panel.error = error.what();
    }
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (panel.previewJob.valid()) ImGui::TextUnformatted("Reading review archives…");
  if (panel.exportJob.valid()) ImGui::TextUnformatted("Writing merged archive…");

  if (panel.preview) {
    const auto &result = panel.preview->result;
    const size_t unanswered = static_cast<size_t>(std::ranges::count(
        panel.choices, std::optional<bcf::BcfMergeSide>{}));
    ImGui::Separator();
    ImGui::TextWrapped("Added %zu    Unchanged %zu    Conflicts %zu    Unresolved %zu",
                       result.added.size(), result.unchanged.size(),
                       result.conflicts.size(), result.unresolved.size() +
                           unanswered + panel.exportUnresolved);
    for (const auto &message : result.unresolved)
      ImGui::TextWrapped("%s", message.c_str());

    const auto drawEntries = [](const char *label, const auto &entries) {
      if (entries.empty() || !ImGui::TreeNode(label)) return;
      const auto height = ImGui::GetTextLineHeightWithSpacing() *
                          static_cast<float>(std::min<size_t>(entries.size(), 5));
      if (ImGui::BeginChild("entries", {0.0f, height})) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(entries.size()));
        while (clipper.Step()) {
          for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
            const auto &entry = entries[static_cast<size_t>(index)];
            ImGui::TextUnformatted(entry.c_str());
            if (ImGui::IsItemHovered()) ShowWrappedTooltip(entry);
          }
        }
      }
      ImGui::EndChild();
      ImGui::TreePop();
    };
    drawEntries("Added entries", result.added);
    drawEntries("Unchanged entries", result.unchanged);

    ImGui::BeginDisabled(busy);
    if (!result.conflicts.empty() &&
        ImGui::BeginTable("BCF merge conflicts", 3,
                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingStretchSame)) {
      ImGui::TableSetupColumn("Conflicting field");
      ImGui::TableSetupColumn("First archive");
      ImGui::TableSetupColumn("Second archive");
      ImGui::TableHeadersRow();
      for (size_t index = 0; index < result.conflicts.size(); ++index) {
        const auto &conflict = result.conflicts[index];
        const auto drawChoice = [&](bcf::BcfMergeSide side,
                                    const char *label, const std::string &value) {
          if (ImGui::RadioButton(label, panel.choices[index] == side)) {
            panel.choices[index] = side;
            panel.error.clear();
            panel.savedPath.clear();
            panel.exportUnresolved = 0;
          }
          ImGui::TextWrapped("%s", value.empty() ? "(empty)" : value.c_str());
        };
        ImGui::PushID(static_cast<int>(index));
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", conflict.location.c_str());
        ImGui::TableNextColumn();
        drawChoice(bcf::BcfMergeSide::Left, "Use first", conflict.left);
        ImGui::TableNextColumn();
        drawChoice(bcf::BcfMergeSide::Right, "Use second", conflict.right);
        ImGui::PopID();
      }
      ImGui::EndTable();
    }
    ImGui::Separator();
    if (ImGui::InputText("New archive path", &panel.outputPath)) {
      panel.savedPath.clear();
      if (panel.exportUnresolved == 0) panel.error.clear();
    }
    ImGui::BeginDisabled(panel.outputPath.empty() || !result.unresolved.empty() ||
                         unanswered != 0 || panel.exportUnresolved != 0);
    if (ImGui::Button("Export merged archive")) {
      panel.error.clear();
      panel.savedPath.clear();
      try {
        std::vector<bcf::BcfMergeChoice> choices;
        choices.reserve(result.conflicts.size());
        for (size_t index = 0; index < result.conflicts.size(); ++index)
          choices.push_back({result.conflicts[index].key, *panel.choices[index]});
        panel.exportJob = std::async(std::launch::async,
            [preview = panel.preview, choices = std::move(choices),
             output = panel.outputPath]() -> BcfArchiveMergePanel::ExportOutcome {
              auto merged = bcf::MergeBcfArchiveEntries(preview->left, preview->right,
                                                        choices);
              if (!merged.unresolved.empty()) {
                std::string diagnostic;
                for (const auto &message : merged.unresolved) {
                  if (!diagnostic.empty()) diagnostic += '\n';
                  diagnostic += message;
                }
                return {std::move(diagnostic), merged.unresolved.size()};
              }
              if (merged.files.empty())
                return {"Resolve each conflicting field before exporting."};
              std::string error;
              if (!bcf::SaveMergedBcfArchive(merged.files,
                      container::util::pathFromUtf8(output), &error)) {
                if (error.empty()) error = "Could not export the merged archive.";
                return {std::move(error)};
              }
              return {};
            });
      } catch (const std::exception &error) {
        panel.error = error.what();
      }
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
  }
  if (!panel.error.empty()) ImGui::TextWrapped("%s", panel.error.c_str());
  if (!panel.savedPath.empty()) TextWrappedPathValue("Saved archive", panel.savedPath);
  ImGui::End();
}

GuiManager::GuiManager()
    : openVdbAuthoring_(std::make_unique<OpenVdbAuthoringPanel>()),
      gltfXmpInspector_(std::make_unique<detail::GltfXmpInspector>()) {}
GuiManager::~GuiManager() { modelFolderScanStop_.request_stop(); }

std::span<const container::renderer::BimCoordinationOverlayIssuePin>
GuiManager::bimIssueOverlayPins() const {
  return std::span<const container::renderer::BimCoordinationOverlayIssuePin>(
      bcfIssueOverlayPins_.data(), bcfIssueOverlayPins_.size());
}

namespace {
bool ReviewProjectSourceNeedsAttention(ReviewProjectSourceStatus status) {
  return status != ReviewProjectSourceStatus::Ready && status != ReviewProjectSourceStatus::Pending;
}

const char *ReviewProjectSourceStatusLabel(ReviewProjectSourceStatus status) {
  switch (status) {
  case ReviewProjectSourceStatus::Ready: return "Ready";
  case ReviewProjectSourceStatus::Missing: return "Missing";
  case ReviewProjectSourceStatus::Changed: return "Different revision";
  case ReviewProjectSourceStatus::Unsupported: return "Unsupported";
  case ReviewProjectSourceStatus::Failed: return "Load failed";
  case ReviewProjectSourceStatus::Pending: return "Pending";
  }
  return "Pending";
}

float ReviewProjectDialogWidth() {
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  return std::clamp(ImGui::GetMainViewport()->WorkSize.x - 24.0f * dpi, 1.0f, 540.0f * dpi);
}
} // namespace

void GuiManager::setReviewProjectUiState(ReviewProjectUiState state) {
  const auto firstIssue = [](const ReviewProjectUiState &value) {
    return std::ranges::find_if(value.sources, [](const auto &source) {
      return ReviewProjectSourceNeedsAttention(source.status);
    });
  };
  const auto issue = firstIssue(state);
  const bool newProject = reviewProjectUiState_.path != state.path;
  const bool newIssue = issue != state.sources.end() &&
      (newProject || firstIssue(reviewProjectUiState_) == reviewProjectUiState_.sources.end());
  if (newIssue || (!state.unresolvedReferences.empty() &&
                  (newProject || reviewProjectUiState_.unresolvedReferences.empty()))) {
    openReviewProjectSources();
  }
  if (!state.diagnostic.empty() && state.diagnostic != reviewProjectUiState_.diagnostic)
    statusMessage_ = state.diagnostic;
  if (newIssue || std::ranges::find(state.sources, selectedReviewProjectSource_, &ReviewProjectSourceRow::key) == state.sources.end())
    selectedReviewProjectSource_ = issue != state.sources.end() ? issue->key
        : state.sources.empty() ? std::string{} : state.sources.front().key;
  reviewProjectUiState_ = std::move(state);
}

void GuiManager::openReviewProjectFileDialog(ReviewProjectCommand command) {
  reviewProjectFileDialog_ = command;
  reviewProjectFileDialogRequested_ = true;
  reviewProjectFileError_.clear();
  reviewProjectFilePathInput_ = command == ReviewProjectCommand::AttachAnnotation ? std::string{} : reviewProjectUiState_.path;
  if (command == ReviewProjectCommand::Save && reviewProjectFilePathInput_.empty())
    reviewProjectFilePathInput_ = std::string("review") + kReviewProjectExtension;
}

void GuiManager::drawReviewProjectFileDialog() {
  if (!reviewProjectFileDialog_)
    return;
  const bool saving = *reviewProjectFileDialog_ == ReviewProjectCommand::Save;
  const bool attaching = *reviewProjectFileDialog_ == ReviewProjectCommand::AttachAnnotation;
  const char *title = attaching ? "Attach BCF reference###ReviewProjectFile" :
      saving ? "Save Project As###ReviewProjectFile" : "Open Project###ReviewProjectFile";
  if (std::exchange(reviewProjectFileDialogRequested_, false))
    ImGui::OpenPopup(title);
  ImGui::SetNextWindowSize({ReviewProjectDialogWidth(), 0.0f}, ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    return;

  if (saving)
    ImGui::TextWrapped("The project stores source references and review context. Save source asset edits through their model export.");
  if (attaching)
    ImGui::TextWrapped("The archive stays a separate file referenced by the project.");
  ImGui::TextUnformatted(attaching ? "BCF archive (.bcf / .bcfzip)" : "Project file (.vsrproject)");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::InputText("##ReviewProjectFilePath", &reviewProjectFilePathInput_))
    reviewProjectFileError_.clear();
  if (ImGui::Button("Browse…##ReviewProjectFile")) {
    try {
      const auto mode = saving ? NativeReviewProjectPickerMode::Save : NativeReviewProjectPickerMode::Open;
      auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
      if (auto path = attaching ? PickNativeBcfArchivePath(owner) : PickNativeReviewProjectPath(owner, mode)) {
        reviewProjectFilePathInput_ = container::util::pathToUtf8(*path);
        reviewProjectFileError_.clear();
      }
    } catch (const std::exception &error) {
      reviewProjectFileError_ = error.what();
    }
  }

  const bool blocked = reviewProjectUiState_.busy || reviewProjectRequest_.has_value() ||
                       (saving && !reviewProjectUiState_.canSave) || (attaching && reviewProjectUiState_.path.empty()) ||
                       reviewProjectFilePathInput_.empty();
  ImGui::BeginDisabled(blocked);
  const char *submitLabel = attaching ? "Attach reference" : saving ? "Save Project" : "Open Project";
  if (ImGui::Button(submitLabel)) {
    try {
      auto path = container::util::pathFromUtf8(reviewProjectFilePathInput_);
      if (saving && path.extension().empty())
        path += kReviewProjectExtension;
      if (attaching ? !IsBcfArchivePath(path) : !IsReviewProjectPath(path))
        throw std::invalid_argument(attaching ? "Enter a .bcf or .bcfzip file path." : "Enter a .vsrproject file path.");
      reviewProjectRequest_ = ReviewProjectRequest{*reviewProjectFileDialog_, container::util::pathToUtf8(path), {}};
      reviewProjectFileDialog_.reset();
      ImGui::CloseCurrentPopup();
    } catch (const std::exception &error) {
      reviewProjectFileError_ = error.what();
    }
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Cancel")) {
    reviewProjectFileDialog_.reset();
    ImGui::CloseCurrentPopup();
  }
  if (!reviewProjectFileError_.empty())
    ImGui::TextWrapped("%s", reviewProjectFileError_.c_str());
  ImGui::EndPopup();
}

void GuiManager::openReviewProjectSources() {
  reviewProjectSourcesVisible_ = true;
  reviewProjectSourcesFocus_ = true;
}

void GuiManager::setReviewRecoveryUiState(ReviewRecoveryUiState state) {
  const bool present = state.offerOnStartup && !state.candidates.empty() && !reviewRecoveryStartupPresented_;
  if (std::ranges::find(state.candidates, selectedReviewRecoveryCandidate_, &ReviewRecoveryCandidateRow::id) ==
      state.candidates.end()) {
    selectedReviewRecoveryCandidate_ = state.candidates.empty() ? std::string{} : state.candidates.front().id;
  }
  if (!state.diagnostic.empty() && state.diagnostic != reviewRecoveryUiState_.diagnostic)
    statusMessage_ = state.diagnostic;
  reviewRecoveryUiState_ = std::move(state);
  if (present) {
    reviewRecoveryStartupPresented_ = true;
    if (!reviewRecoveryVisible_)
      openReviewRecoveryCenter();
  }
}

void GuiManager::openReviewRecoveryCenter(bool refresh) {
  reviewRecoveryVisible_ = true;
  reviewRecoveryFocus_ = true;
  if (refresh && !reviewRecoveryUiState_.busy && !reviewRecoveryRequest_)
    reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Refresh, {}};
}

void GuiManager::drawReviewRecoveryCenter(const GuiPanelBounds &workArea) {
  if (!reviewRecoveryVisible_)
    return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const glm::vec2 size{540.0f * dpi, 430.0f * dpi};
  const auto initial = constrainGuiPanelToWorkArea(workArea.position, workArea.size,
      {workArea.position + (workArea.size - size) * 0.5f, size});
  ImGui::SetNextWindowPos({initial.position.x, initial.position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({initial.size.x, initial.size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(reviewRecoveryFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }

  const auto &state = reviewRecoveryUiState_;
  const auto displayName = [](const ReviewRecoveryCandidateRow &row) -> std::string_view {
    if (!row.label.empty()) return row.label;
    if (!row.projectPath.empty()) return row.projectPath;
    return "Unsaved review session";
  };
  const bool busy = state.busy || reviewRecoveryRequest_.has_value();
  if (ImGui::Begin("Project Recovery", &reviewRecoveryVisible_)) {
    if (state.busy)
      ImGui::TextDisabled("Recovery operation in progress");
    if (!state.diagnostic.empty())
      ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.candidates.empty() && !state.busy) {
      ImGui::TextWrapped("No complete recovery checkpoints found.");
    } else if (!state.candidates.empty()) {
      const float rows = static_cast<float>(std::min<size_t>(state.candidates.size() + 1, 6));
      constexpr auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
      if (ImGui::BeginTable("RecoveryCheckpoints", 2, flags, {0.0f, rows * ImGui::GetFrameHeightWithSpacing()})) {
        ImGui::TableSetupColumn("Project or session", ImGuiTableColumnFlags_WidthStretch, 0.58f);
        ImGui::TableSetupColumn("Checkpoint time", ImGuiTableColumnFlags_WidthStretch, 0.42f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        for (const auto &row : state.candidates) {
          ImGui::PushID(row.id.c_str());
          ImGui::TableNextColumn();
          const std::string label = std::string(displayName(row)) + "###RecoveryCheckpoint";
          if (ImGui::Selectable(label.c_str(), selectedReviewRecoveryCandidate_ == row.id, ImGuiSelectableFlags_SpanAllColumns))
            selectedReviewRecoveryCandidate_ = row.id;
          ShowItemTooltip(row.projectPath.empty() ? displayName(row) : std::string_view(row.projectPath));
          ImGui::TableNextColumn();
          ImGui::TextWrapped("%s", row.timestamp.c_str());
          ImGui::PopID();
        }
        ImGui::EndTable();
      }
    }

    const auto selection = std::ranges::find(state.candidates, selectedReviewRecoveryCandidate_, &ReviewRecoveryCandidateRow::id);
    if (selection != state.candidates.end()) {
      ImGui::SeparatorText("Selected checkpoint");
      if (!selection->projectPath.empty())
        TextWrappedPathValue("Project file", selection->projectPath);
      if (!selection->diagnostic.empty())
        ImGui::TextWrapped("%s", selection->diagnostic.c_str());
      if (state.inspection && state.inspection->candidateId == selection->id) {
        const auto &inspection = *state.inspection;
        if (!inspection.diagnostic.empty())
          ImGui::TextWrapped("%s", inspection.diagnostic.c_str());
        if (!inspection.sourceIssues.empty()) {
          ImGui::TextUnformatted("Source mappings to review");
          for (const auto &issue : inspection.sourceIssues) {
            ImGui::Bullet();
            ImGui::TextWrapped("%s", issue.c_str());
          }
        } else if (inspection.diagnostic.empty()) {
          ImGui::TextWrapped("Checkpoint inspection complete.");
        }
      }

      const float contentRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
      const auto sameLineIfFits = [&](const char *label) {
        const auto &style = ImGui::GetStyle();
        const float nextWidth = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
        if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + nextWidth <= contentRight)
          ImGui::SameLine();
      };
      ImGui::BeginDisabled(busy || selection->unavailable);
      if (ImGui::Button("Inspect checkpoint"))
        reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Inspect, selection->id};
      sameLineIfFits("Recover checkpoint");
      if (ImGui::Button("Recover checkpoint"))
        reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Recover, selection->id};
      ShowItemTooltip("Open the selected checkpoint as an unsaved review. You can inspect it first.");
      sameLineIfFits("Discard…");
      if (ImGui::Button("Discard…")) {
        reviewRecoveryDiscardCandidate_ = selection->id;
        ImGui::OpenPopup("Discard recovery checkpoints");
      }
      ImGui::EndDisabled();
    }

    ImGui::Spacing();
    ImGui::BeginDisabled(busy);
    if (ImGui::SmallButton("Refresh checkpoints"))
      reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Refresh, {}};
    ImGui::EndDisabled();
    if (ImGui::SmallButton("Dismiss"))
      reviewRecoveryVisible_ = false;

    if (!reviewRecoveryDiscardCandidate_.empty()) {
      ImGui::SetNextWindowSize({ReviewProjectDialogWidth(), 0.0f}, ImGuiCond_Appearing);
      if (ImGui::BeginPopupModal("Discard recovery checkpoints", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const auto target = std::ranges::find(state.candidates, reviewRecoveryDiscardCandidate_, &ReviewRecoveryCandidateRow::id);
        if (target != state.candidates.end()) {
          const auto name = displayName(*target);
          ImGui::TextWrapped("Discard all recovery checkpoints for this session?");
          ImGui::TextWrapped("%.*s", static_cast<int>(name.size()), name.data());
          if (!target->projectPath.empty())
            TextWrappedPathValue("Project file", target->projectPath);
          ImGui::TextWrapped("Latest complete checkpoint  %s", target->timestamp.c_str());
        } else {
          ImGui::TextWrapped("This recovery session is no longer available.");
        }
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        ImGui::BeginDisabled(busy || target == state.candidates.end() || target->unavailable);
        const bool confirm = ImGui::Button("Discard checkpoints");
        ImGui::EndDisabled();
        const auto &style = ImGui::GetStyle();
        const float cancelWidth = ImGui::CalcTextSize("Cancel").x + 2.0f * style.FramePadding.x;
        if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + cancelWidth <= right)
          ImGui::SameLine();
        const bool cancel = ImGui::Button("Cancel");
        if (confirm)
          reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Discard, reviewRecoveryDiscardCandidate_};
        if (confirm || cancel) {
          reviewRecoveryDiscardCandidate_.clear();
          ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
      }
    }
  }
  ImGui::End();
  if (!reviewRecoveryVisible_) {
    reviewRecoveryStartupPresented_ = true;
    reviewRecoveryDiscardCandidate_.clear();
    if (!reviewRecoveryRequest_)
      reviewRecoveryRequest_ = ReviewRecoveryRequest{ReviewRecoveryCommand::Dismiss, {}};
  }
}

void GuiManager::drawReviewProjectSources(const GuiPanelBounds &workArea) {
  if (!reviewProjectSourcesVisible_)
    return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto initial = constrainGuiPanelToWorkArea(
      workArea.position, workArea.size,
      {workArea.position + glm::vec2(workArea.size.x - 470.0f * dpi, 64.0f * dpi), {450.0f * dpi, 480.0f * dpi}});
  ImGui::SetNextWindowPos({initial.position.x, initial.position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({initial.size.x, initial.size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(reviewProjectSourcesFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (ImGui::Begin("Project sources", &reviewProjectSourcesVisible_)) {
    const auto &state = reviewProjectUiState_;
    if (!state.path.empty())
      TextWrappedPathValue("Project file", state.path);
    if (reviewRecoveryUiState_.recovered)
      ImGui::TextWrapped("Recovered review edits awaiting manual save");
    else if (reviewRecoveryUiState_.dirty)
      ImGui::TextWrapped("Unsaved review edits");
    if (state.busy)
      ImGui::TextDisabled("Project operation in progress");
    if (!state.diagnostic.empty())
      ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.sources.empty()) {
      ImGui::TextWrapped("Open a project to review its source files.");
    } else if (ImGui::BeginTable("ReviewProjectSources", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
      ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Different revision").x);
      ImGui::TableHeadersRow();
      for (const auto &source : state.sources) {
        ImGui::PushID(source.key.c_str());
        ImGui::TableNextColumn();
        const char *name = source.label.empty() ? source.key.c_str() : source.label.c_str();
        if (ImGui::Selectable((std::string(name) + "###ReviewProjectSource").c_str(),
                              source.key == selectedReviewProjectSource_, ImGuiSelectableFlags_SpanAllColumns))
          selectedReviewProjectSource_ = source.key;
        ShowItemTooltip(source.path);
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", ReviewProjectSourceStatusLabel(source.status));
        ImGui::PopID();
      }
      ImGui::EndTable();
    }

    const auto selected = std::ranges::find(state.sources, selectedReviewProjectSource_, &ReviewProjectSourceRow::key);
    if (selected != state.sources.end()) {
      ImGui::SeparatorText("Selected source");
      if (!selected->path.empty())
        TextWrappedPathValue("Source file", selected->path);
      if (!selected->diagnostic.empty())
        ImGui::TextWrapped("%s", selected->diagnostic.c_str());
      ImGui::BeginDisabled(state.busy || reviewProjectRequest_.has_value());
      if (ImGui::Button("Relink source…")) {
        reviewProjectRelinkKey_ = selected->key;
        reviewProjectRelinkError_.clear();
        reviewProjectRelinkInspectedInput_.reset();
        reviewProjectRelinkPathInput_.clear();
        if (state.pendingRelink && state.pendingRelink->sourceKey == selected->key) {
          reviewProjectRelinkPathInput_ = state.pendingRelink->replacementPath;
          reviewProjectRelinkInspectedInput_ = reviewProjectRelinkPathInput_;
        }
        reviewProjectRelinkDialogRequested_ = true;
      }
      ImGui::EndDisabled();
    }
    if (!state.unresolvedReferences.empty() &&
        ImGui::TreeNodeEx("Unresolved review references", ImGuiTreeNodeFlags_DefaultOpen)) {
      for (const auto &reference : state.unresolvedReferences) {
        ImGui::Bullet();
        ImGui::TextWrapped("%s", reference.c_str());
      }
      ImGui::TreePop();
    }
    ImGui::SeparatorText("Annotation references");
    for (const auto &path : state.annotationReferences) {
      ImGui::Bullet();
      TextWrappedPathValue("", path);
    }
    ImGui::BeginDisabled(state.path.empty() || state.busy || reviewProjectRequest_.has_value());
    if (ImGui::SmallButton("Attach BCF reference…"))
      openReviewProjectFileDialog(ReviewProjectCommand::AttachAnnotation);
    ImGui::EndDisabled();
    if (state.path.empty())
      ShowItemTooltip("Open or save a project to attach an archive reference.", ImGuiHoveredFlags_AllowWhenDisabled);
  }
  ImGui::End();
}

void GuiManager::drawReviewProjectRelinkDialog() {
  if (reviewProjectRelinkKey_.empty())
    return;
  constexpr auto title = "Relink project source";
  if (std::exchange(reviewProjectRelinkDialogRequested_, false))
    ImGui::OpenPopup(title);
  ImGui::SetNextWindowSize({ReviewProjectDialogWidth(), 0.0f}, ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    return;

  const auto &state = reviewProjectUiState_;
  const auto source = std::ranges::find(state.sources, reviewProjectRelinkKey_, &ReviewProjectSourceRow::key);
  if (source != state.sources.end()) {
    if (!source->label.empty()) ImGui::TextWrapped("%s", source->label.c_str());
    TextWrappedPathValue("Current reference", source->path);
  }
  const bool busy = state.busy || reviewProjectRequest_.has_value();
  ImGui::TextUnformatted("Replacement file");
  ImGui::BeginDisabled(busy || source == state.sources.end());
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::InputText("##ReviewProjectReplacement", &reviewProjectRelinkPathInput_))
    reviewProjectRelinkError_.clear();
  if (ImGui::Button("Browse…##ReviewProjectRelink")) {
    try {
      auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
      if (auto path = PickNativeModelPath(owner, NativeModelPickerMode::OpenModel)) {
        reviewProjectRelinkPathInput_ = container::util::pathToUtf8(*path);
        reviewProjectRelinkError_.clear();
      }
    } catch (const std::exception &error) {
      reviewProjectRelinkError_ = error.what();
    }
  }
  ImGui::BeginDisabled(reviewProjectRelinkPathInput_.empty());
  if (ImGui::Button("Inspect replacement")) {
    reviewProjectRelinkInspectedInput_ = reviewProjectRelinkPathInput_;
    reviewProjectUiState_.pendingRelink.reset();
    reviewProjectRequest_ = ReviewProjectRequest{ReviewProjectCommand::InspectRelink,
                                                reviewProjectRelinkPathInput_, reviewProjectRelinkKey_};
    reviewProjectRelinkError_.clear();
  }
  ImGui::EndDisabled();

  const auto &candidate = state.pendingRelink;
  bool finish = false;
  if (candidate && candidate->sourceKey == reviewProjectRelinkKey_ &&
      reviewProjectRelinkInspectedInput_ == reviewProjectRelinkPathInput_) {
    TextWrappedPathValue("Inspected file", candidate->replacementPath);
    switch (candidate->match) {
    case ReviewProjectRelinkMatch::Identical:
      ImGui::TextWrapped("The file matches the saved source fingerprint.");
      finish = ImGui::Button("Relink matching source");
      break;
    case ReviewProjectRelinkMatch::Changed:
      ImGui::TextWrapped("This file differs from the saved source. Review references in this source may become unresolved.");
      finish = ImGui::Button("Use as new revision");
      break;
    case ReviewProjectRelinkMatch::Invalid:
      ImGui::TextWrapped("The replacement could not be used.");
      break;
    }
    if (!candidate->diagnostic.empty())
      ImGui::TextWrapped("%s", candidate->diagnostic.c_str());
  } else if (busy) {
    ImGui::TextDisabled("Checking replacement…");
  } else if (reviewProjectRelinkInspectedInput_ && !state.diagnostic.empty()) {
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
  }
  ImGui::EndDisabled();

  ImGui::BeginDisabled(busy);
  const bool cancel = ImGui::Button("Cancel");
  ImGui::EndDisabled();
  if (finish || cancel) {
    reviewProjectRequest_ = ReviewProjectRequest{
        finish ? ReviewProjectCommand::ConfirmRelink : ReviewProjectCommand::CancelRelink,
        finish ? candidate->replacementPath : std::string{}, reviewProjectRelinkKey_};
    reviewProjectRelinkKey_.clear();
    reviewProjectRelinkInspectedInput_.reset();
    ImGui::CloseCurrentPopup();
  }
  if (!reviewProjectRelinkError_.empty())
    ImGui::TextWrapped("%s", reviewProjectRelinkError_.c_str());
  ImGui::EndPopup();
}

void GuiManager::clearStandaloneBcfIssuePins() {
  if (activeStandaloneBcfViewpoint_) {
    bcfIssueOverlayPins_.clear();
    activeStandaloneBcfViewpoint_ = nullptr;
  }
}

void GuiManager::setSectionPlaneState(const SectionPlaneState &state) {
  sectionPlaneState_ = state;
  const float normalLength = glm::length(sectionPlaneState_.normal);
  sectionPlaneState_.normal =
      normalLength > 0.0001f ? sectionPlaneState_.normal / normalLength
                             : glm::vec3{0.0f, 1.0f, 0.0f};
  sectionPlaneState_.visualPlaneSize =
      std::clamp(sectionPlaneState_.visualPlaneSize, 0.1f, 100000.0f);
  sectionPlaneState_.visualPlaneOpacity =
      std::clamp(sectionPlaneState_.visualPlaneOpacity, 0.05f, 1.0f);
  sectionPlaneState_.visualPlaneLineWidth =
      std::clamp(sectionPlaneState_.visualPlaneLineWidth, 0.5f, 8.0f);
  sectionPlaneAxis_ = -1;
}

void GuiManager::applyViewpointPresentation(const ViewpointPresentationState &state) {
  setSectionPlaneState(state.sectionPlane);
  bimBoxClipState_ = state.boxClip;
  bimFloorPlanOverlayState_ = state.floorPlan;
  if (state.serviceRoutes)
    bimServiceRouteOverlaySettings_ = *state.serviceRoutes;
  bimClipCapHatchingUiState_ = state.clipCapHatching;
  bimLayerVisibilityState_ = state.layers;
}

void GuiManager::applyViewpointBimFilters(const BimFilterState &filter,
                                        const BimPhaseTimelineUiState &timeline) {
  bimFilterState_ = filter;
  bimPhaseTimelineUiState_ = timeline;
  selectedBimStoreyRangeIndex_ = -1;
}

void GuiManager::setSectionPlaneVisualEditable(bool editable) {
  sectionPlaneState_.visualPlaneEditable =
      editable && sectionPlaneState_.enabled &&
      sectionPlaneState_.visualPlaneVisible;
}

void GuiManager::applyBimElevationDisplayIntent(
    const BimElevationViewRequest &request) {
  appliedBimElevationStyle_ = request.style;
  gBufferViewMode_ = GBufferViewMode::Lit;
  switch (appliedBimElevationStyle_) {
  case BimElevationTechnicalStyle::Shaded:
    wireframeSettings_.enabled = false;
    break;
  case BimElevationTechnicalStyle::ShadedWithLines:
    wireframeSettings_.enabled = wireframeSupported_;
    wireframeSettings_.mode = WireframeMode::Overlay;
    wireframeSettings_.depthTest = request.useDepthTestedLines;
    wireframeSettings_.color = {0.02f, 0.02f, 0.02f};
    wireframeSettings_.overlayIntensity = 0.70f;
    wireframeSettings_.lineWidth = wireframeWideLineSupported_ ? 1.25f : 1.0f;
    break;
  case BimElevationTechnicalStyle::HiddenLine:
    wireframeSettings_.enabled = wireframeSupported_;
    wireframeSettings_.mode = WireframeMode::Full;
    wireframeSettings_.depthTest = true;
    wireframeSettings_.color = {0.02f, 0.02f, 0.02f};
    wireframeSettings_.overlayIntensity = 1.0f;
    wireframeSettings_.lineWidth = wireframeWideLineSupported_ ? 1.5f : 1.0f;
    break;
  }
  if (request.syncSectionPlaneToView) {
    sectionPlaneState_.enabled = true;
    sectionPlaneAxis_ = -1;
    sectionPlaneState_.normal = elevationNormalForPreset(request.preset);
  }
  statusMessage_ =
      std::string("Applied BIM ") + CameraViewPresetLabel(request.preset) +
      " elevation (" + BimElevationTechnicalStyleLabel(request.style) + ")";
}

void GuiManager::initialize(VkInstance instance, VkDevice device,
                            VkPhysicalDevice physicalDevice,
                            VkQueue graphicsQueue, uint32_t graphicsQueueFamily,
                            RenderingPassHandle renderPass, uint32_t imageCount,
                            GLFWwindow *window,
                            const std::string &defaultModelPath,
                            float defaultImportScale,
                            const std::filesystem::path &editorLayoutPath) {
  if (initialized_)
    return;

  editorLayoutFilename_ = util::pathToUtf8(editorLayoutFile(editorLayoutPath));
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  auto &io = ImGui::GetIO();
  io.IniFilename = editorLayoutFilename_.empty() ? nullptr : editorLayoutFilename_.c_str();
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
  LoadEditorFont();

  if (!ImGui_ImplGlfw_InitForVulkan(window, true)) {
    ImGui::DestroyContext();
    throw std::runtime_error("Failed to initialize ImGui GLFW backend");
  }
  initialized_ = true;
  // The X11 content-scale helper reads the initialized GLFW backend state.
  const float dpiScale = std::clamp(ImGui_ImplGlfw_GetContentScaleForWindow(window), 0.75f, 2.5f);
  ApplyEditorStyle(renderPass->colorFormats.front(), dpiScale);
  vulkanBackendContext_ = {instance, device, physicalDevice, graphicsQueue,
                           graphicsQueueFamily};

  std::array<VkDescriptorPoolSize, 11> poolSizes = {{
      {VK_DESCRIPTOR_TYPE_SAMPLER, 1000},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1000},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1000},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1000},
      {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1000},
      {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1000},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1000},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1000},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1000},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1000},
      {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1000},
  }};

  VkDescriptorPoolCreateInfo poolInfo{};
  poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
  poolInfo.maxSets = 1000 * static_cast<uint32_t>(poolSizes.size());
  poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
  poolInfo.pPoolSizes = poolSizes.data();

  try {
    if (createOwnedDescriptorPool(device, &poolInfo, nullptr, &descriptorPool_) !=
        VK_SUCCESS) {
      throw std::runtime_error("Failed to create ImGui descriptor pool");
    }
    initializeVulkanBackend(renderPass, imageCount);

    defaultModelPath_ = defaultModelPath;
    modelPathInput_ = defaultModelPath;
    const auto importScaleIt =
        std::ranges::find(kImportScaleValues, defaultImportScale);
    importScaleIndex_ =
        importScaleIt != kImportScaleValues.end()
            ? static_cast<int>(importScaleIt - kImportScaleValues.begin())
            : 0;
    importScale_ = kImportScaleValues[static_cast<size_t>(importScaleIndex_)];
    discoverSampleModels();
  } catch (...) {
    shutdown(device);
    throw;
  }
}

void GuiManager::initializeVulkanBackend(RenderingPassHandle renderPass,
                                         uint32_t imageCount) {
  if (imageCount < 2)
    throw std::invalid_argument("ImGui requires at least two swapchain images");
  const auto& context = vulkanBackendContext_;
  ImGui_ImplVulkan_InitInfo initInfo{};
  initInfo.ApiVersion = VK_API_VERSION_1_4;
  initInfo.Instance = context.instance;
  initInfo.PhysicalDevice = context.physicalDevice;
  initInfo.Device = context.device;
  initInfo.QueueFamily = context.graphicsQueueFamily;
  initInfo.Queue = context.graphicsQueue;
  initInfo.DescriptorPool = descriptorPool_;
  initInfo.UseDynamicRendering = true;
  initInfo.PipelineInfoMain = guiPipelineInfo(renderPass);
  initInfo.MinImageCount = imageCount;
  initInfo.ImageCount = imageCount;
  initInfo.CheckVkResultFn = CheckVkResult;

  if (!ImGui_ImplVulkan_Init(&initInfo))
    throw std::runtime_error("Failed to initialize ImGui Vulkan backend");
  swapchainColorFormat_ = renderPass->colorFormats.front();
  swapchainImageCount_ = imageCount;
  ++swapchainRenderingGeneration_;
}

void GuiManager::discoverSampleModels() {
  sampleModelOptions_.clear();
  selectedSampleModelIndex_ = -1;
  std::unordered_set<std::string> knownModelPaths;

  const auto appendOption = [&](std::string label,
                                const std::filesystem::path &path) {
    if (!knownModelPaths.insert(ModelPathKey(path)).second) {
      return;
    }

    SampleModelOption option{};
    option.label = std::move(label);
    option.path = container::util::pathToUtf8(path);
    sampleModelOptions_.push_back(std::move(option));
  };

  const auto sampleRoot = ResolveSampleModelsRoot();
  if (sampleRoot) {
    std::error_code error;
    for (std::filesystem::directory_iterator it(*sampleRoot, error), end;
         !error && it != end; it.increment(error)) {
      std::error_code directoryError;
      if (!it->is_directory(directoryError)) {
        continue;
      }

      std::string selectedVariant;
      const auto modelPath =
          PreferredSampleModelPath(it->path(), selectedVariant);
      if (!modelPath) {
        continue;
      }

      std::string label = container::util::pathToUtf8(it->path().filename());
      if (!selectedVariant.empty() && selectedVariant != "glTF") {
        label += " (" + selectedVariant + ")";
      }
      appendOption(std::move(label), *modelPath);
    }
  }

  for (const KnownSampleAsset &asset : kKnownAuxiliarySampleAssets) {
    const auto modelPath = ResolveRelativeAssetPath(asset.relativePath);
    if (!modelPath) {
      continue;
    }

    appendOption(asset.label, *modelPath);
  }
  for (const DiscoveredSampleAsset &asset : DiscoverAuxiliarySampleAssets()) {
    appendOption(asset.label, asset.path);
  }

  std::ranges::sort(sampleModelOptions_, {}, &SampleModelOption::label);
  selectedSampleModelIndex_ = sampleModelIndexForPath(modelPathInput_);
}

int GuiManager::sampleModelIndexForPath(const std::string &path) const {
  if (path.empty()) {
    return -1;
  }

  const std::string target = ModelPathKey(container::util::pathFromUtf8(path));
  for (size_t i = 0; i < sampleModelOptions_.size(); ++i) {
    if (ModelPathKey(container::util::pathFromUtf8(
            sampleModelOptions_[i].path)) == target) {
      return static_cast<int>(i);
    }
  }

  return -1;
}

void GuiManager::queueModelLoadRequest(std::string path, float importScale,
                                       std::string label,
                                       std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions) {
  pendingModelLoadRequest_ = ModelLoadRequest{.path = std::move(path),
                                              .importScale = importScale,
                                              .label = std::move(label),
                                              .openVdbOptions = std::move(openVdbOptions)};
}

void GuiManager::queueModelUnloadRequest() {
  pendingModelLoadRequest_ = ModelLoadRequest{.label = "unload model",
                                             .unload = true};
}

void GuiManager::queueModelMergeRequest(std::string path, std::string parentName,
    std::optional<int> incomingScene, const glm::mat4& placementMatrix,
    std::optional<std::array<double, 16>> authoredPlacement) {
  if (!isGltfMergePath(path))
    throw std::invalid_argument("Choose a .gltf or .glb file to import");
  if (parentName.empty() || parentName.find('\0') != std::string::npos ||
      std::ranges::all_of(parentName, [](unsigned char value) { return std::isspace(value) != 0; }))
    throw std::invalid_argument("Enter a name for the imported scene's parent");
  if (incomingScene && *incomingScene < 0)
    throw std::invalid_argument("Scene index must be zero or greater");
  std::array<double, 16> placement;
  for (int column = 0; column < 4; ++column)
    for (int row = 0; row < 4; ++row)
      placement[size_t(column * 4 + row)] = placementMatrix[column][row];
  container::geometry::gltf::ValidateGltfMergePlacement(placement);
  if (authoredPlacement) {
    container::geometry::gltf::ValidateGltfMergePlacement(*authoredPlacement);
    for (int column = 0; column < 4; ++column)
      for (int row = 0; row < 4; ++row)
        if (static_cast<float>((*authoredPlacement)[size_t(column * 4 + row)]) != placementMatrix[column][row])
          throw std::invalid_argument("Authored merge placement must match its binary32 runtime matrix");
  }
  ModelLoadRequest request;
  request.label = path;
  request.path = std::move(path);
  request.merge = ModelMergeRequest{std::move(parentName), incomingScene, placementMatrix, std::move(authoredPlacement)};
  pendingModelLoadRequest_ = std::move(request);
}

void GuiManager::resetModelInspectionState() {
  lightEditControls_.setSnapshot({});
  gltfXmpInspector_->setSource(nullptr, 0, 0);
  resetSceneNodeAuthoring();
  materialInspector_={};materialEditRequests_.clear();materialBindingSelectionRequest_.reset();
  materialBindingOperationRequest_.reset();materialAssignmentDraft_.reset();
  materialTextureEditRequest_.reset();materialTextureDrafts_={};
  materialCatalogSelectionRequest_.reset();materialRetirementRequest_.reset();
  resourceCatalog_={};resourceCatalogSelectionRequest_.reset();resourceRetirementRequest_.reset();resourceCatalogUiError_.clear();
  materialDraftProperty_.reset();materialGesture_=0;materialNameActive_=false;materialNameEdited_=false;
  materialNameDraft_.fill('\0');materialInspectorError_.clear();
  savedScenePath_.clear();
  sceneSaveRequest_.reset();
  linkedSceneSaveRequest_.reset();
  renderSetupRequest_.reset();
  renderSetupNameInput_.clear();
  setRenderSetupState({});
  materialVariantControls_={};
  gltfSceneControls_={};
  // ImGui retains an active InputText buffer independently of std::string.
  // Reload on its next submission so a completed model change cannot restore
  // the old model's search text into the strings cleared below.
  if (auto *context = ImGui::GetCurrentContext();
      context != nullptr && context->InputTextState.ID != 0u)
    context->InputTextState.ReloadUserBufAndMoveToEnd();
  bimFilterState_ = {};
  bimPhaseTimelineUiState_ = {};
  bimFloorPlanOverlayState_ = {};
  bimElevationViewState_ = {};
  appliedBimElevationStyle_ = BimElevationTechnicalStyle::Shaded;
  bimElevationViewRequest_.reset();
  bimDrawingExportUiState_.exportRequested = false;
  bimLayerVisibilityState_ = {};
  bimQuickFilterSearch_.clear();
  bimPropertySearch_.clear();
  bimRelationshipSearch_.clear();
  bimRelationshipBrowserCache_.clear();
  bimElementSearch_.clear();
  bimElementSearchCache_.clear();
  sectionPlaneState_ = {};
  sectionPlaneAxis_ = 1;
  bimBoxClipState_ = {};
  selectedBimStoreyRangeIndex_ = -1;
  bimSelectionSets_.clear();
  bimSelectionSetFederationKey_.clear();
  selectedBimSelectionSetIndex_ = -1;
  nextBimSelectionSetId_ = 1;
  bimHardClashFirstGroup_ = {};
  bimHardClashSecondGroup_ = {};
  bimHardClashRunRequest_.reset();
  bimHardClashCancelRequest_ = false;
  setBimHardClashState({});
  bimSunHoursDraft_.reset();
  bimSunHoursRunRequest_.reset();
  bimSunHoursCancelRequest_ = false;
  setBimSunHoursState({});
  bcfIssueOverlayPins_.clear();
  activeStandaloneBcfViewpoint_ = nullptr;
  sceneHierarchyParentCandidateCache_ = {};
  sceneHierarchyCache_.clear();
  bimSpatialHierarchyRows_ = {};
  bimSpatialHierarchySearch_.clear();
  sceneHierarchySubmittedRows_ = 0u;
  bimMeasurementModelPath_.clear();
  bimMeasurementEffectiveImportScale_ = 1.0f;
  bimMeasurementObjectCount_ = 0;
  bimMeasurementPointA_ = {};
  bimMeasurementPointB_ = {};
  bimMeasurementPointC_ = {};
  bimMeasurementAnnotations_.clear();
  nextBimMeasurementAnnotationId_ = 1;
  selectedBimMeasurementAnnotationIndex_ = -1;
  viewportNavFreeRotateActive_ = viewportNavPanActive_ = false;
}

bool GuiManager::queueSampleModelLoadRequest(std::string_view label) {
  const auto found =
      std::ranges::find(sampleModelOptions_, label, &SampleModelOption::label);
  if (found == sampleModelOptions_.end())
    return false;
  selectedSampleModelIndex_ =
      static_cast<int>(found - sampleModelOptions_.begin());
  modelPathInput_ = found->path;
  queueModelLoadRequest(modelPathInput_, importScale_, found->label);
  statusMessage_ = "Model load requested: " + found->label + " @ " +
                   ImportScaleLabel(importScale_);
  return true;
}

void GuiManager::shutdown(VkDevice device) {
  if (!initialized_)
    return;

  endFrame();
  if (ImGui::GetIO().BackendRendererUserData != nullptr)
    ImGui_ImplVulkan_Shutdown();
  ImGui_ImplGlfw_Shutdown();
  ImGui::DestroyContext();

  if (descriptorPool_ != VK_NULL_HANDLE) {
    destroyOwnedDescriptorPool(device, descriptorPool_, nullptr);
    descriptorPool_ = VK_NULL_HANDLE;
  }

  initialized_ = false;
  imguiFrameOpen_ = false;
  swapchainColorFormat_ = VK_FORMAT_UNDEFINED;
  swapchainImageCount_ = 0;
  vulkanBackendContext_ = {};
}

void GuiManager::updateSwapchainRendering(RenderingPassHandle renderPass,
                                          uint32_t imageCount) {
  if (!initialized_)
    return;

  const auto pipeline = guiPipelineInfo(renderPass);
  const auto colorFormat = renderPass->colorFormats.front();
  if (colorFormat == swapchainColorFormat_ && imageCount == swapchainImageCount_)
    return;
  if (imageCount < 2)
    throw std::invalid_argument("ImGui requires at least two swapchain images");

  endFrame();
  if (imageCount != swapchainImageCount_) {
    // SetMinImageCount leaves the backend's actual upload-buffer ring size
    // unchanged. Restart only the Vulkan backend to change ImageCount.
    ImGui_ImplVulkan_Shutdown();
    initializeVulkanBackend(renderPass, imageCount);
  } else {
    ImGui_ImplVulkan_CreateMainPipeline(&pipeline);
    swapchainColorFormat_ = colorFormat;
    ++swapchainRenderingGeneration_;
  }
  ApplyEditorStyle(swapchainColorFormat_, ImGui::GetStyle().FontScaleDpi);
}

void GuiManager::setMsaaSampleState(std::span<const uint32_t> options,
                                    uint32_t activeSamples) {
  msaaSampleOptions_.assign(options.begin(), options.end());
  if (msaaSampleOptions_.empty()) {
    msaaSampleOptions_.push_back(1u);
  }
  msaaSamples_ = activeSamples == 0u ? 1u : activeSamples;
}

std::optional<uint32_t> GuiManager::consumeMsaaSampleChange() {
  auto requested = pendingMsaaSamples_;
  pendingMsaaSamples_.reset();
  return requested;
}

void GuiManager::setRenderEngineOptions(
    std::vector<RenderEngineOption> options,
    container::renderer::RenderTechniqueId active) {
  renderEngineOptions_ = std::move(options);
  activeRenderEngine_ = active;
  const bool pendingAvailable =
      pendingRenderEngineChange_.has_value() &&
      std::ranges::any_of(renderEngineOptions_,
                          [pending = *pendingRenderEngineChange_](
                              const RenderEngineOption& option) {
                            return option.available && option.id == pending;
                          });
  if (pendingRenderEngineChange_ == activeRenderEngine_ || !pendingAvailable) {
    pendingRenderEngineChange_.reset();
  }
}

std::optional<container::renderer::RenderTechniqueId>
GuiManager::consumeRenderEngineChange() {
  auto requested = pendingRenderEngineChange_;
  pendingRenderEngineChange_.reset();
  return requested;
}
bool GuiManager::consumeReferenceAutofocusRequest() {
  return std::exchange(referenceAutofocusRequested_, false);
}

container::renderer::RenderTechniqueId GuiManager::activeRenderEngine() const {
  return activeRenderEngine_;
}

void GuiManager::setRenderTechniqueDebugState(
    GuiRenderTechniqueDebugState state) {
  renderTechniqueDebugState_ = std::move(state);
  if (renderTechniqueDebugState_.displayModes.empty()) {
    return;
  }

  const uint32_t currentMode = static_cast<uint32_t>(gBufferViewMode_);
  const bool currentModeSupported =
      std::ranges::any_of(renderTechniqueDebugState_.displayModes,
                          [currentMode](
                              const GuiRenderTechniqueDisplayMode &mode) {
                            return mode.value == currentMode;
                          });
  if (!currentModeSupported) {
    gBufferViewMode_ = static_cast<GBufferViewMode>(
        renderTechniqueDebugState_.displayModes.front().value);
  }
}

const char *GuiManager::rasterDisplayLabel() const {
  const auto &available = renderTechniqueDebugState_.displayModes;
  const uint32_t mode = static_cast<uint32_t>(gBufferViewMode_);
  const auto selected = std::ranges::find(available, mode, &GuiRenderTechniqueDisplayMode::value);
  const auto selectedFallback = std::ranges::find(kDisplayModeDefinitions, gBufferViewMode_,
                                                   &DisplayModeDefinition::mode);
  return selected != available.end() ? selected->label.c_str()
      : available.empty() && selectedFallback != kDisplayModeDefinitions.end() ? selectedFallback->label
      : "Lit";
}

void GuiManager::drawRasterDisplaySelector(const char *label) {
  if (!ImGui::BeginCombo(label, rasterDisplayLabel()))
    return;
  const auto drawItem = [&](const char *name, GBufferViewMode value) {
    const bool active = gBufferViewMode_ == value;
    if (ImGui::Selectable(name, active))
      gBufferViewMode_ = value;
    if (active)
      ImGui::SetItemDefaultFocus();
  };
  const auto &available = renderTechniqueDebugState_.displayModes;
  if (available.empty()) {
    for (const auto &modeOption : kDisplayModeDefinitions)
      drawItem(modeOption.label, modeOption.mode);
  } else {
    for (const auto &modeOption : available)
      drawItem(modeOption.label.c_str(), static_cast<GBufferViewMode>(modeOption.value));
  }
  ImGui::EndCombo();
}

void GuiManager::drawReferenceDisplaySelector(const char *label) {
  using Display = renderer::ReferencePathDisplayMode;
  int pathDisplay = static_cast<int>(referencePathDisplay_);
  if (ImGui::Combo(label, &pathDisplay, "Beauty\0Standard error\0"))
    referencePathDisplay_ = static_cast<Display>(pathDisplay);
  if (referencePathDisplay_ == Display::StandardError) {
    if (referenceGround_.mode == renderer::ReferenceGroundMode::ShadowMatte)
      ImGui::TextDisabled("Standard error is unavailable for shadow matte.");
    else
      ImGui::TextWrapped("Relative RGB error. Black = 0%%, cyan = 1%%, yellow = 10%%, red = 100%%+, gray = fewer than two samples.");
  }
}

void GuiManager::setPhysicsPanelState(PhysicsPanelState state) {
  physicsPanelState_ = std::move(state);
}

const GuiRenderTechniqueDebugState &
GuiManager::renderTechniqueDebugState() const {
  return renderTechniqueDebugState_;
}

std::optional<ModelLoadRequest> GuiManager::consumeModelLoadRequest() {
  std::optional<ModelLoadRequest> request = std::move(pendingModelLoadRequest_);
  pendingModelLoadRequest_.reset();
  return request;
}

void GuiManager::startFrame() {
  if (!initialized_)
    return;
  endFrame();
  auto* window = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
  const float dpiScale = std::clamp(ImGui_ImplGlfw_GetContentScaleForWindow(window), 0.75f, 2.5f);
  if (dpiScale != ImGui::GetStyle().FontScaleDpi)
    ApplyEditorStyle(swapchainColorFormat_, dpiScale);
  ImGui_ImplVulkan_NewFrame();
  ImGui_ImplGlfw_NewFrame();
  ImGui::NewFrame();
  recordRendererPresentationChanges();
  imguiFrameOpen_ = true;
  sceneEditGestureActive_ = false;
  lightEditControls_.processInput();
  updateEditorHistoryRoute();
  processEditorKeyboardShortcuts();
}

static const char* historyScopeName(EditorHistoryScope scope) {
  switch (scope) {
    case EditorHistoryScope::AuthoredObjects: return kReviewSceneObjectWindow;
    case EditorHistoryScope::DatasetRecipe: return kDatasetRecipeWindow;
    case EditorHistoryScope::Scene: return "Native scene";
  }
  return "";
}

void GuiManager::updateEditorHistoryRoute() {
  // Sample once for keyboard, menu and toolbar. Navigation can move to a
  // menu or the toolbar button between mouse press and release.
  const auto& gui = *ImGui::GetCurrentContext();
  const bool holdingButton = std::exchange(historyButtonActive_, false);
  std::optional<EditorHistoryScope> focused;
  if (!holdingButton && gui.OpenPopupStack.empty()) {
    focused = EditorHistoryScope::Scene;
    for (auto* window = gui.NavWindow; window; window = window->ParentWindow) {
      const std::string_view name = window->Name;
      if (name == "##MainMenuBar" || (window->Flags & ImGuiWindowFlags_ChildMenu)) {
        focused.reset();
        break;
      }
      if (name == kReviewSceneObjectWindow && reviewSceneObjectControls_.visible()) {
        focused = EditorHistoryScope::AuthoredObjects;
        break;
      }
      if (name == kDatasetRecipeWindow && datasetRecipeVisible_) {
        focused = EditorHistoryScope::DatasetRecipe;
        break;
      }
    }
  }
  const bool recipeReady = !datasetRecipeState_.busy && !datasetRecipeRequest_;
  editorHistory_ = routeEditorHistory(editorHistory_.scope, focused, gui.IO.WantTextInput,
      {canUndoEdit_, canRedoEdit_}, reviewSceneObjectControls_.historyAvailability(),
      {recipeReady && datasetRecipeState_.canUndo, recipeReady && datasetRecipeState_.canRedo});
}

void GuiManager::requestEditorHistory(EditHistoryRequest request) {
  const bool redo = request == EditHistoryRequest::Redo;
  if (request == EditHistoryRequest::None || !(redo ? editorHistory_.canRedo : editorHistory_.canUndo)) return;
  switch (editorHistory_.scope) {
    case EditorHistoryScope::Scene:
      editHistoryRequest_ = request;
      break;
    case EditorHistoryScope::AuthoredObjects:
      reviewSceneObjectControls_.submitRequest(
          {.action = redo ? ReviewSceneObjectAction::Redo : ReviewSceneObjectAction::Undo});
      break;
    case EditorHistoryScope::DatasetRecipe:
      using Command = DatasetRecipeRequest::Command;
      submitDatasetRecipeRequest({.command = redo ? Command::Redo : Command::Undo});
      break;
  }
}

void GuiManager::processEditorKeyboardShortcuts() {
  if (ImGui::GetIO().WantTextInput || ImGui::IsAnyItemActive() || ImGui::IsAnyMouseDown() ||
      ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))
    return;

  constexpr auto reviewModifiers = ImGuiMod_Ctrl | ImGuiMod_Shift;
  if (datasetRecipeVisible_ && datasetRecipeFocused_ &&
      ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_S)) {
    if (datasetRecipeState_.draft && !datasetRecipeState_.busy)
      submitDatasetRecipeRequest({.command = DatasetRecipeRequest::Command::Save});
    return;
  }
  if (editorHistory_.scope == EditorHistoryScope::AuthoredObjects &&
      reviewSceneObjectControls_.hasDraftEdits() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    reviewSceneObjectControls_.cancelDraft();
    return;
  }
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O))
    pendingOpenModel_ = true;
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F))
    pendingEditorSection_ = ControlsSection::BimFind;
  if (ImGui::IsKeyChordPressed(reviewModifiers | ImGuiKey_P))
    pendingEditorSection_ = ControlsSection::BimProperties;
  if (ImGui::IsKeyChordPressed(reviewModifiers | ImGuiKey_V))
    pendingEditorSection_ = ControlsSection::BimViewpoints;
  if (ImGui::IsKeyChordPressed(reviewModifiers | ImGuiKey_M)) {
    measurementsVisible_ = true;
    measurementsFocusRequested_ = true;
    measurementsKeyboardEntryRequested_ = true;
  }
  if (ImGui::IsKeyChordPressed(reviewModifiers | ImGuiKey_E))
    pendingImageExport_ = true;
  if (ImGui::IsKeyChordPressed(ImGuiKey_F10))
    pendingKeyboardFileMenu_ = true;
  if (ImGui::IsKeyChordPressed(ImGuiKey_F4))
    pendingKeyboardViewportFocus_ = true;

  if (ImGui::IsKeyChordPressed(ImGuiKey_F5))
    shaderReloadRequested_ = true;
  if (rendererDiagnosticsReportDraft_.empty() &&
      ImGui::IsKeyChordPressed(reviewModifiers | ImGuiKey_D))
    openRendererDiagnostics();
  if (!savedScenePath_.empty() && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_S))
    sceneSaveRequest_ = savedScenePath_;
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y) ||
      ImGui::IsKeyChordPressed(reviewModifiers | ImGuiKey_Z))
    requestEditorHistory(EditHistoryRequest::Redo);
  else if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z))
    requestEditorHistory(EditHistoryRequest::Undo);
}

void GuiManager::endFrame() {
  if (!initialized_ || !imguiFrameOpen_)
    return;
  ImGui::EndFrame();
  imguiFrameOpen_ = false;
}

void GuiManager::render(VkCommandBuffer commandBuffer) {
  if (!initialized_ || !imguiFrameOpen_)
    return;
  ImGui::Render();
  imguiFrameOpen_ = false;
  ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), commandBuffer);
}

void GuiManager::drawModelLoadingProgress(std::string_view label,
                                          bool unloading,
                                          std::string_view stage) {
  if (!initialized_ || !imguiFrameOpen_)
    return;

  const ImGuiViewport *viewport = ImGui::GetMainViewport();
  const ImVec2 workSize(std::max(1.0f, viewport->WorkSize.x),
                        std::max(1.0f, viewport->WorkSize.y));
  ImGui::SetNextWindowPos(viewport->WorkPos);
  ImGui::SetNextWindowSize(workSize);
  ImGui::SetNextWindowBgAlpha(0.88f);
  constexpr ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
      ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoDocking;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  if (ImGui::Begin("##ModelLoadingProgress", nullptr, flags)) {
    const float panelWidth = std::min(440.0f, workSize.x);
    const float panelHeight = std::min(220.0f, workSize.y);
    const ImVec2 panelPosition(
        viewport->WorkPos.x + (workSize.x - panelWidth) * 0.5f,
        viewport->WorkPos.y + (workSize.y - panelHeight) * 0.5f);
    ImDrawList *drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(
        panelPosition,
        ImVec2(panelPosition.x + panelWidth, panelPosition.y + panelHeight),
        ImGui::GetColorU32(ImGuiCol_PopupBg), 8.0f);
    drawList->AddRect(
        panelPosition,
        ImVec2(panelPosition.x + panelWidth, panelPosition.y + panelHeight),
        ImGui::GetColorU32(ImGuiCol_Border), 8.0f);

    constexpr float tau = 6.28318530718f;
    const float time = static_cast<float>(ImGui::GetTime());
    const ImVec2 spinnerCenter(panelPosition.x + 32.0f,
                               panelPosition.y + 34.0f);
    const ImVec4 accent = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    for (int dot = 0; dot < 12; ++dot) {
      const float angle = tau * static_cast<float>(dot) / 12.0f + time * 3.0f;
      ImVec4 color = accent;
      color.w *= 0.2f + 0.8f * static_cast<float>(dot + 1) / 12.0f;
      drawList->AddCircleFilled(
          ImVec2(spinnerCenter.x + std::cos(angle) * 10.0f,
                 spinnerCenter.y + std::sin(angle) * 10.0f),
          2.3f, ImGui::ColorConvertFloat4ToU32(color));
    }
    ImGui::SetCursorScreenPos(
        ImVec2(panelPosition.x + 56.0f, panelPosition.y + 26.0f));
    ImGui::TextUnformatted(unloading ? "Unloading model" : "Loading model");

    ImGui::SetCursorScreenPos(
        ImVec2(panelPosition.x + 20.0f, panelPosition.y + 62.0f));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                           std::max(1.0f, panelWidth - 40.0f));
    if (!label.empty()) {
      ImGui::TextUnformatted(label.data(), label.data() + label.size());
      ImGui::Spacing();
    }
    if (stage.empty()) {
      ImGui::TextUnformatted(unloading ? "Releasing scene resources..."
                                      : "Preparing scene resources...");
    } else {
      ImGui::TextUnformatted(stage.data(), stage.data() + stage.size());
    }
    ImGui::PopTextWrapPos();

    const float barWidth = std::max(1.0f, panelWidth - 40.0f);
    const ImVec2 barPosition(panelPosition.x + 20.0f,
                             panelPosition.y + panelHeight - 24.0f);
    drawList->AddRectFilled(
        barPosition, ImVec2(barPosition.x + barWidth, barPosition.y + 4.0f),
        ImGui::GetColorU32(ImGuiCol_FrameBg), 2.0f);
    const float segmentWidth = barWidth * 0.3f;
    const float segmentOffset =
        (barWidth - segmentWidth) * (0.5f + 0.5f * std::sin(time * 2.0f));
    drawList->AddRectFilled(
        ImVec2(barPosition.x + segmentOffset, barPosition.y),
        ImVec2(barPosition.x + segmentOffset + segmentWidth,
               barPosition.y + 4.0f),
        ImGui::GetColorU32(ImGuiCol_CheckMark), 2.0f);
  }
  ImGui::End();
  ImGui::PopStyleVar(3);
}

void GuiManager::drawViewportInteractionControls(
    const ViewportInteractionState &state,
    const std::function<void(ViewportTool)> &setTool,
    const std::function<void(TransformSpace)> &setTransformSpace,
    const std::function<void(TransformAxis)> &setTransformAxis,
    const std::function<void(ViewportNavigationStyle)> &setNavigationStyle,
    const std::function<void(bool)> &setTransformSnapEnabled) {
  if (!initialized_)
    return;

  const auto activateTool = [&](ViewportTool tool) {
    if (tool == ViewportTool::Measure) {
      if (componentAlignmentOwnsViewport()) {
        openComponentAlignment();
        return;
      }
      measurementsVisible_ = true;
      measurementsFocusRequested_ = true;
    }
    if (setTool)
      setTool(tool);
  };
  if (measurementToolChange_ && !componentAlignmentOwnsViewport()) {
    activateTool(*measurementToolChange_);
    measurementToolChange_.reset();
  }

  const auto& style = ImGui::GetStyle();
  const float padding = kEditorCommandPadding * style.FontScaleDpi;
  const float height = ImGui::GetFrameHeight() + 2.f * padding;
  constexpr auto flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoFocusOnAppearing;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {style.WindowPadding.x, padding});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  const bool visible = ImGui::BeginViewportSideBar("##EditorCommands", ImGui::GetMainViewport(),
                                                  ImGuiDir_Up, height, flags);
  ImGui::PopStyleVar(2);
  if (!visible) {
    ImGui::End();
    return;
  }

  const ImVec2 barOrigin = ImGui::GetWindowPos();
  const ImVec2 barSize = ImGui::GetWindowSize();
  ImGui::GetWindowDrawList()->AddLine({barOrigin.x, barOrigin.y + barSize.y - 1.f},
      {barOrigin.x + barSize.x, barOrigin.y + barSize.y - 1.f}, ImGui::GetColorU32(ImGuiCol_Border));

  const bool inspectorOpen = sceneControlsVisible_.value_or(false);
  if (inspectorOpen)
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
  if (ImGui::Button("Inspector"))
    sceneControlsVisible_ = !inspectorOpen;
  ShowItemTooltip(inspectorOpen ? "Hide scene controls" : "Show scene controls");
  if (inspectorOpen)
    ImGui::PopStyleColor();
  ImGui::SameLine(0.f, 2.f * style.ItemSpacing.x);

  struct ToolOption {
    ViewportTool tool;
    const char* label;
    const char* tooltip;
  };
  const std::array tools{
      ToolOption{ViewportTool::Select, "Select", "Select visible geometry."},
      ToolOption{ViewportTool::Translate, "Move", "Drag an arrow or the center box to move the selection."},
      ToolOption{ViewportTool::Rotate, "Rotate", "Drag a ring to rotate the selection."},
      ToolOption{ViewportTool::Scale, "Scale", "Drag a box handle to scale the selection."},
      ToolOption{ViewportTool::Measure, componentAlignmentOwnsViewport() ? "Align pick" : "Measure",
                 componentAlignmentOwnsViewport() ? "Focus Align components." : "Pick two points on geometry (M)."}};
  const float optionsWidth = ImGui::CalcTextSize("Tool settings").x + 2.f * style.FramePadding.x;
  const float available = ImGui::GetContentRegionAvail().x;
  float toolRowWidth = optionsWidth;
  for (const auto& option : tools)
    toolRowWidth += ImGui::CalcTextSize(option.label).x + 2.f * style.FramePadding.x + style.ItemSpacing.x;
  if (toolRowWidth <= available) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.f, 0.f, 0.f, 0.f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {3.f * style.FontScaleDpi, style.ItemSpacing.y});
    for (const auto& option : tools) {
      if (ToolButton(option.label, option.tool, state.tool, option.tooltip))
        activateTool(option.tool);
      ImGui::SameLine();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
  } else {
    const auto active = std::ranges::find(tools, state.tool, &ToolOption::tool);
    const float comboWidth = std::min(105.f * style.FontScaleDpi,
        available - optionsWidth - style.ItemSpacing.x);
    ImGui::SetNextItemWidth(std::max(1.f, comboWidth));
    if (ImGui::BeginCombo("##ViewportTool", active == tools.end() ? "Tool" : active->label)) {
      for (const auto& option : tools)
        if (ImGui::Selectable(option.label, state.tool == option.tool))
          activateTool(option.tool);
      ImGui::EndCombo();
    }
    ImGui::SameLine();
  }

  if (ImGui::Button("Tool settings"))
    ImGui::OpenPopup("Viewport options");
  ShowItemTooltip("Transform space, axis constraints, navigation, and snapping.");
  if (ImGui::BeginPopup("Viewport options")) {
    ImGui::SeparatorText("Viewport options");
    const float fieldWidth = 144.f * style.FontScaleDpi;
    int transformSpace = static_cast<int>(state.transformSpace);
    constexpr const char* spaces[] = {"Local", "World"};
    ImGui::SetNextItemWidth(fieldWidth);
    if (ImGui::Combo("Space", &transformSpace, spaces, IM_ARRAYSIZE(spaces)) && setTransformSpace)
      setTransformSpace(static_cast<TransformSpace>(transformSpace));

    int transformAxis = static_cast<int>(state.transformAxis);
    constexpr const char* axes[] = {"Free", "X", "Y", "Z"};
    ImGui::SetNextItemWidth(fieldWidth);
    if (ImGui::Combo("Axis", &transformAxis, axes, IM_ARRAYSIZE(axes)) && setTransformAxis)
      setTransformAxis(static_cast<TransformAxis>(transformAxis));

    int navigationStyle = static_cast<int>(state.navigationStyle);
    constexpr const char* navigationStyles[] = {"Revit", "Blender"};
    ImGui::SetNextItemWidth(fieldWidth);
    if (ImGui::Combo("Navigation", &navigationStyle, navigationStyles, IM_ARRAYSIZE(navigationStyles)) &&
        setNavigationStyle)
      setNavigationStyle(static_cast<ViewportNavigationStyle>(navigationStyle));
    ShowItemTooltip(state.navigationStyle == ViewportNavigationStyle::Revit
                        ? "Revit: middle drag pans, Shift+middle orbits."
                        : "Blender: middle drag orbits, Shift+middle pans.");

    bool snap = state.transformSnapEnabled;
    if (ImGui::Checkbox("Snap transforms", &snap) && setTransformSnapEnabled)
      setTransformSnapEnabled(snap);
    ShowItemTooltip("Snap Move to 0.25, Rotate to 15 deg, Scale to 0.1.");
    const auto axis = state.transformAxis == TransformAxis::Free ? state.hoverTransformAxis : state.transformAxis;
    if (state.gesture != ViewportGesture::None || axis != TransformAxis::Free)
      ImGui::TextDisabled("%s  /  %s", ViewportGestureLabel(state.gesture), TransformAxisLabel(axis));
    ImGui::EndPopup();
  }
  ImGui::End();
}

namespace {
using renderer::MeasurementSnapKind;
using renderer::MeasurementUnitStatus;
using renderer::MeasurementAreaPlane;

constexpr ImU32 kSurfaceSelectionFill = IM_COL32(58, 197, 211, 64);
constexpr ImU32 kSurfaceBoundaryColor = IM_COL32(255, 180, 69, 255);
constexpr ImU32 kSurfaceNonManifoldColor = IM_COL32(248, 80, 104, 255);
constexpr ImU32 kSurfaceVolumeIssueColor = IM_COL32(237, 151, 255, 255);
constexpr ImU32 kBoxClippedSurfaceFill = IM_COL32(56, 214, 240, 118);
constexpr ImU32 kBoxClippedSolidFill = IM_COL32(171, 124, 248, 62);
constexpr ImU32 kSurfaceHoverColor = IM_COL32(229, 242, 255, 255);

constexpr std::array kMeasurementSnaps{
    std::pair{MeasurementSnapKind::HitPoint, "Visible surface hit"},
    std::pair{MeasurementSnapKind::Vertex, "Mesh vertex"},
    std::pair{MeasurementSnapKind::Edge, "Mesh edge"},
    std::pair{MeasurementSnapKind::EdgeMidpoint, "Mesh edge midpoint"},
    std::pair{MeasurementSnapKind::FaceInterior, "Face interior"},
    std::pair{MeasurementSnapKind::BoundsCorner, "Bounds corner"},
    std::pair{MeasurementSnapKind::BoundsCenter, "Bounds center"},
};

const char *MeasurementSnapLabel(MeasurementSnapKind kind) {
  const auto found = std::ranges::find_if(kMeasurementSnaps, [kind](const auto &snap) {
    return snap.first == kind;
  });
  return found == kMeasurementSnaps.end() ? "Measurement point" : found->second;
}

bool FiniteMeasurementPosition(const glm::dvec3 &position) {
  return std::isfinite(position.x) && std::isfinite(position.y) &&
         std::isfinite(position.z);
}

std::string MeasurementLengthLabel(double distance, renderer::MeasurementDisplayUnit unit,
                                   bool calibrated) {
  const auto display = renderer::GetMeasurementDisplayUnits(unit, calibrated);
  const bool useFixedPrecision = calibrated && std::abs(distance) < 1.0e6;
  const double millimeters = useFixedPrecision ? std::round(distance * 1000.0) : 0.0;
  const double value = useFixedPrecision
      ? (millimeters == 0.0 ? 0.0 : millimeters * (display.multiplier / 1000.0))
      : distance * display.multiplier;
  char label[96];
  if (!std::isfinite(value))
    return "Unavailable";
  if (useFixedPrecision) {
    // Each metric preference displays the same nearest-millimetre precision.
    using Unit = renderer::MeasurementDisplayUnit;
    const int decimals = unit == Unit::Meters ? 3 : unit == Unit::Centimeters ? 1 : 0;
    std::snprintf(label, sizeof(label), "%.*f %s", decimals, value, display.suffix);
  } else {
    std::snprintf(label, sizeof(label), "%.6g %s", value, display.suffix);
  }
  return label;
}

std::string MeasurementMagnitudeLabel(double magnitude, renderer::MeasurementDisplayUnits units) {
  const double value = magnitude * units.multiplier;
  if (!std::isfinite(value))
    return "Unavailable";
  char label[96];
  std::snprintf(label, sizeof(label), "%.6g %s", value, units.suffix);
  return label;
}

std::string MeasurementAreaLabel(double areaWorld, renderer::MeasurementDisplayUnit unit,
                                 const renderer::MeasurementScale &scale) {
  const auto units = renderer::GetMeasurementAreaDisplayUnits(unit, scale.metersPerRendererUnit.has_value());
  const double factor = scale.metersPerRendererUnit.value_or(1.0);
  return MeasurementMagnitudeLabel(areaWorld * factor * factor, units);
}

std::string MeasurementVolumeLabel(double volumeWorld, renderer::MeasurementDisplayUnit unit,
                                   const renderer::MeasurementScale &scale) {
  const auto units = renderer::GetMeasurementVolumeDisplayUnits(unit, scale.metersPerRendererUnit.has_value());
  const double factor = scale.metersPerRendererUnit.value_or(1.0);
  return MeasurementMagnitudeLabel(volumeWorld * factor * factor * factor, units);
}

renderer::MeasurementScale ApplyMeasurementScaleDeclaration(
    renderer::MeasurementScale scale, std::optional<double> declaredScale) {
  if (!scale.metersPerRendererUnit && declaredScale)
    return {MeasurementUnitStatus::Declared, declaredScale};
  return scale;
}

bool DrawMeasurementScaleDeclaration(renderer::MeasurementScale scale,
                                     std::optional<double> &declaredScale, double &scaleInput) {
  if (scale.status == MeasurementUnitStatus::Known && !declaredScale)
    return false;
  if (scale.status == MeasurementUnitStatus::Incompatible)
    ImGui::TextWrapped("Source scales differ. Declare a shared scene scale to use metric units.");
  else if (scale.status == MeasurementUnitStatus::Unknown)
    ImGui::TextWrapped("Scene scale is unknown. Declare it to use metric units.");
  else if (scale.status == MeasurementUnitStatus::Declared)
    ImGui::TextDisabled("Declared scale  %.6g m per renderer unit", *scale.metersPerRendererUnit);

  ImGui::TextUnformatted("Metres per renderer unit");
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputDouble("##Measurement scale", &scaleInput, 0.0, 0.0, "%.9g");
  bool changed = false;
  ImGui::BeginDisabled(!std::isfinite(scaleInput) || scaleInput <= 0.0);
  if (ImGui::SmallButton("Declare scale")) {
    declaredScale = scaleInput;
    changed = true;
  }
  ImGui::EndDisabled();
  if (declaredScale && ImGui::SmallButton("Clear declaration")) {
    declaredScale.reset();
    changed = true;
  }
  return changed;
}

void DrawMeasurementCoordinates(const char *id, glm::dvec3 &position) {
  ImGui::TextDisabled("Renderer X / Y / Z");
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputScalarN(id, ImGuiDataType_Double, glm::value_ptr(position),
                     3, nullptr, nullptr, "%.10g");
}

bool MeasurementItemActivatedByNavigation() {
  const auto &gui = *ImGui::GetCurrentContext();
  const ImGuiID id = ImGui::GetItemID();
  return id != 0 && (gui.NavActivateId == id || gui.NavActivatePressedId == id);
}

std::string PlanarLoopLabel(size_t index) {
  return index == 0 ? "Outer loop" : "Hole " + std::to_string(index);
}

const char *PlanarAreaDiagnostic(renderer::PlanarAreaError error) {
  using Error = renderer::PlanarAreaError;
  switch (error) {
  case Error::None: return "";
  case Error::InsufficientPoints: return "Add at least three distinct vertices.";
  case Error::NonFinitePoint: return "Enter finite coordinates within the supported range.";
  case Error::DegenerateLoop: return "The loop has no enclosed area or contains a collapsed edge.";
  case Error::OffPlane: return "This vertex lies outside the coplanarity tolerance. Move it onto the plane or choose an axis projection.";
  case Error::SelfIntersection: return "This loop crosses or touches itself. Move or remove the affected vertices.";
  case Error::IntersectingLoops: return "This loop crosses or touches another loop. Keep each hole separate and inside the outline.";
  case Error::HoleOutside: return "The hole must lie entirely inside the outer loop.";
  case Error::NestedHoles: return "Move the hole outside the other hole.";
  case Error::TriangulationFailed: return "The closed outline could not be filled. Review its edges and hole clearances.";
  }
  return "Area is unavailable.";
}

void DrawMeasurementDistance(const renderer::ViewportDistance &distance,
                             renderer::MeasurementDisplayUnit unit, bool calibrated) {
  ImGui::TextWrapped("Straight-line distance  %s",
                    MeasurementLengthLabel(distance.distance, unit, calibrated).c_str());
  ImGui::TextWrapped("Horizontal projection  %s",
                    MeasurementLengthLabel(distance.horizontalDistance, unit, calibrated).c_str());
  ImGui::TextWrapped("Elevation difference  %s",
                    MeasurementLengthLabel(distance.elevationDelta, unit, calibrated).c_str());
}

void DrawMeasurementPath(const renderer::ViewportRulerDistance &path, bool chained,
                         renderer::MeasurementDisplayUnit unit, bool calibrated) {
  if (!chained) {
    DrawMeasurementDistance(path.endpointSpan, unit, calibrated);
    return;
  }
  ImGui::TextWrapped("Chain total  %s", MeasurementLengthLabel(path.total.distance, unit, calibrated).c_str());
  for (size_t index = 0; index < path.segments.size(); ++index) {
    const auto &segment = path.segments[index];
    const std::string label = "Segment " + std::to_string(index + 1) + "  |  " +
        MeasurementLengthLabel(segment.distance, unit, calibrated) + "###MeasurementSegment";
    ImGui::PushID(static_cast<int>(index));
    if (ImGui::TreeNode(label.c_str())) {
      DrawMeasurementDistance(segment, unit, calibrated);
      ImGui::TreePop();
    }
    ImGui::PopID();
  }
  if (ImGui::TreeNode("Start to end")) {
    DrawMeasurementDistance(path.endpointSpan, unit, calibrated);
    ImGui::TreePop();
  }
}

using util::ReviewMeasurement;
using util::ReviewMeasurementAnchor;
using util::ReviewMeasurementCanonicalUnit;
using util::ReviewMeasurementDisplayUnit;
using util::ReviewMeasurementKind;
using util::ReviewMeasurementStatus;

bool MeasurementNeedsRebind(ReviewMeasurementStatus status) {
  return status == ReviewMeasurementStatus::SourceChanged || status == ReviewMeasurementStatus::Unresolved ||
         status == ReviewMeasurementStatus::Ambiguous;
}

std::optional<renderer::MeasurementDisplayUnit> RulerDisplayUnit(ReviewMeasurementDisplayUnit unit) {
  switch (unit) {
  case ReviewMeasurementDisplayUnit::Meters: return renderer::MeasurementDisplayUnit::Meters;
  case ReviewMeasurementDisplayUnit::Centimeters: return renderer::MeasurementDisplayUnit::Centimeters;
  case ReviewMeasurementDisplayUnit::Millimeters: return renderer::MeasurementDisplayUnit::Millimeters;
  default: return std::nullopt;
  }
}

renderer::MeasurementScale AnnotationScale(const ReviewMeasurement &annotation) {
  return {static_cast<MeasurementUnitStatus>(annotation.calibrationStatus), annotation.metersPerRendererUnit};
}

util::ReviewMeasurementPoint MeasurementStoragePoint(glm::dvec3 point) {
  return {point.x, point.y, point.z};
}

glm::dvec3 MeasurementWorldPoint(const util::ReviewMeasurementPoint &point) {
  return {point[0], point[1], point[2]};
}

template<typename To, typename From, size_t Count, typename Convert>
std::optional<std::array<To, Count>> ConvertMeasurementVertices(
    const std::optional<std::array<From, Count>> &vertices, Convert convert) {
  if (!vertices)
    return std::nullopt;
  std::array<To, Count> result;
  std::ranges::transform(*vertices, result.begin(), convert);
  return result;
}

MeasurementCandidate AnnotationCandidate(const ReviewMeasurementAnchor &anchor) {
  return {.kind = static_cast<MeasurementSnapKind>(anchor.snapKind),
          .worldPosition = MeasurementWorldPoint(anchor.worldPosition), .occurrenceLabel = anchor.occurrenceLabel,
          .metersPerRendererUnit = anchor.metersPerRendererUnit,
          .worldEdge = ConvertMeasurementVertices<glm::dvec3>(anchor.worldEdge, MeasurementWorldPoint),
          .worldFace = ConvertMeasurementVertices<glm::dvec3>(anchor.worldFace, MeasurementWorldPoint),
          .annotationSource = anchor.source};
}

ReviewMeasurementAnchor AnnotationAnchor(const MeasurementCandidate &point, bool fromGeometry,
                                         ReviewMeasurementStatus status) {
  return {.worldPosition = MeasurementStoragePoint(point.worldPosition), .fromGeometry = fromGeometry,
          .snapKind = static_cast<util::ReviewMeasurementSnapKind>(point.kind), .occurrenceLabel = point.occurrenceLabel,
          .metersPerRendererUnit = point.metersPerRendererUnit,
          .worldEdge = ConvertMeasurementVertices<util::ReviewMeasurementPoint>(point.worldEdge, MeasurementStoragePoint),
          .worldFace = ConvertMeasurementVertices<util::ReviewMeasurementPoint>(point.worldFace, MeasurementStoragePoint),
          .source = point.annotationSource, .status = status};
}

ReviewMeasurementStatus AnnotationAnchorStatus(std::span<const ReviewMeasurementAnchor> anchors) {
  return std::ranges::all_of(anchors, [](const auto &anchor) {
    return anchor.status == ReviewMeasurementStatus::Verified;
  }) ? ReviewMeasurementStatus::Verified : ReviewMeasurementStatus::Unverified;
}

bool HasStoredPlanarOutline(const ReviewMeasurement &record) {
  if (record.loopVertexCounts.empty() || record.anchors.size() > util::kMaxReviewMeasurementPlanarVertices)
    return false;
  size_t remaining = record.anchors.size();
  for (const auto count : record.loopVertexCounts) {
    if (count < 3 || count > remaining)
      return false;
    remaining -= count;
  }
  return remaining == 0;
}

void ApplyMeasurementAnnotationObservation(ReviewMeasurement &record, const ReviewMeasurement &observation) {
  record.status = observation.status;
  if (MeasurementNeedsRebind(record.status)) {
    // The witness and recorded geometry remain intact until an exact
    // observation succeeds or the reviewer explicitly replaces the anchor.
    for (size_t index = 0; index < std::min(record.anchors.size(), observation.anchors.size()); ++index)
      record.anchors[index].status = observation.anchors[index].status;
    return;
  }
  record.anchors = observation.anchors;
  record.canonicalUnit = observation.canonicalUnit;
  record.canonicalValue = observation.canonicalValue;
  record.horizontalDistance = observation.horizontalDistance;
  record.elevationDelta = observation.elevationDelta;
  record.calibrationStatus = observation.calibrationStatus;
  record.metersPerRendererUnit = observation.metersPerRendererUnit;
  record.circle = observation.circle;
  record.thickness = observation.thickness;
}

std::string CircleDistanceLabel(double canonicalLength, renderer::MeasurementDisplayUnit unit, bool calibrated) {
  return MeasurementMagnitudeLabel(canonicalLength, renderer::GetMeasurementDisplayUnits(unit, calibrated));
}

bool IsBoundaryCircle(const ReviewMeasurement &record) {
  return record.kind == ReviewMeasurementKind::Circle && record.circle &&
      record.circle->mode == util::ReviewMeasurementCircleMode::ClosedBoundary;
}

const char *ThicknessDirectionLabel(util::ReviewMeasurementThicknessMode mode) {
  return mode == util::ReviewMeasurementThicknessMode::ExplicitWorld ? "Explicit world direction"
                                                                   : "Inward geometric normal";
}

void DrawThicknessEndpoints(const std::optional<glm::dvec3> &entry,
                            const std::optional<glm::dvec3> &exit,
                            const std::optional<glm::dvec3> &direction) {
  if (direction)
    ImGui::TextWrapped("Unit direction X / Y / Z  %.6g, %.6g, %.6g", direction->x, direction->y, direction->z);
  if (entry)
    ImGui::TextWrapped("Entry (circle)  %.9g, %.9g, %.9g", entry->x, entry->y, entry->z);
  if (exit)
    ImGui::TextWrapped("Exit (diamond)  %.9g, %.9g, %.9g", exit->x, exit->y, exit->z);
}

bool IsMeshQuantity(ReviewMeasurementKind kind) {
  return kind >= ReviewMeasurementKind::SurfaceArea && kind <= ReviewMeasurementKind::RegionVolume;
}

bool IsCircleRimSnap(MeasurementSnapKind kind) {
  return kind == MeasurementSnapKind::HitPoint || kind == MeasurementSnapKind::Vertex ||
         kind == MeasurementSnapKind::Edge || kind == MeasurementSnapKind::EdgeMidpoint;
}

renderer::ViewportMeasurementCircle StoredCircleFit(const util::ReviewMeasurementCircle &circle) {
  return {.status = renderer::MeasurementCircleStatus::Valid,
          .center = MeasurementWorldPoint(circle.center), .axis = MeasurementWorldPoint(circle.axis),
          .radius = circle.radius, .radialRms = circle.radialRms, .radialMaximum = circle.radialMaximum,
          .planarityMaximum = circle.planarityMaximum, .radialTolerance = circle.radialTolerance,
          .planarityTolerance = circle.planarityTolerance, .coverageDegrees = circle.coverageDegrees,
          .sampleCount = circle.sampleCount};
}

void DrawCircleFitValues(const renderer::ViewportMeasurementCircle &fit, const renderer::MeasurementScale &scale,
                         renderer::MeasurementDisplayUnit unit, bool closedBoundary) {
  const auto length = [&](double value) {
    return CircleDistanceLabel(value * scale.metersPerRendererUnit.value_or(1.0), unit,
                               scale.metersPerRendererUnit.has_value());
  };
  ImGui::TextWrapped("%zu distinct samples from %s", fit.sampleCount,
                    closedBoundary ? "the closed mesh boundary" : "picked rim geometry");
  if (fit.valid()) {
    ImGui::TextWrapped("Fitted diameter  %s", length(2.0 * fit.radius).c_str());
    ImGui::TextWrapped("Fitted radius  %s", length(fit.radius).c_str());
    ImGui::TextWrapped("Center in renderer coordinates  %.9g, %.9g, %.9g", fit.center.x, fit.center.y, fit.center.z);
    ImGui::TextWrapped("Plane normal (unit axis)  %.6g, %.6g, %.6g", fit.axis.x, fit.axis.y, fit.axis.z);
  } else {
    ImGui::TextWrapped("%s", renderer::MeasurementCircleStatusText(fit.status));
  }
  if (fit.radialTolerance > 0.0) {
    ImGui::TextWrapped("Arc coverage  %.1f deg", fit.coverageDegrees);
    ImGui::TextWrapped("Radial RMS residual  %s", length(fit.radialRms).c_str());
    ImGui::TextWrapped("Maximum radial deviation  %s / %s tolerance",
                       length(fit.radialMaximum).c_str(), length(fit.radialTolerance).c_str());
  }
  if (fit.planarityTolerance > 0.0)
    ImGui::TextWrapped("Maximum plane deviation  %s / %s tolerance",
                       length(fit.planarityMaximum).c_str(), length(fit.planarityTolerance).c_str());
  if (ImGui::TreeNode("Fit criteria")) {
    ImGui::TextWrapped("The fit uses tessellated geometry in the renderer frame. It requires %s. "
                       "Maximum radial deviation is limited to 1%% of the fitted radius, and plane deviation to 0.5%%.",
        closedBoundary ? "six distinct samples and 270 degrees of coverage" : "three distinct samples and 90 degrees of coverage");
    ImGui::TreePop();
  }
}

std::string AnnotationValueLabel(const ReviewMeasurement &annotation) {
  const auto unit = RulerDisplayUnit(annotation.displayUnit).value_or(renderer::MeasurementDisplayUnit::Meters);
  if (annotation.kind == ReviewMeasurementKind::Circle)
    return "Diameter " + CircleDistanceLabel(annotation.canonicalValue, unit,
                                             annotation.canonicalUnit == ReviewMeasurementCanonicalUnit::Meters);
  if (annotation.kind == ReviewMeasurementKind::Thickness)
    return "Thickness " + MeasurementMagnitudeLabel(annotation.canonicalValue,
        renderer::GetMeasurementDisplayUnits(unit, annotation.canonicalUnit == ReviewMeasurementCanonicalUnit::Meters));
  switch (annotation.canonicalUnit) {
  case ReviewMeasurementCanonicalUnit::Meters:
  case ReviewMeasurementCanonicalUnit::RendererUnits:
    return MeasurementLengthLabel(annotation.canonicalValue, unit,
                                  annotation.canonicalUnit == ReviewMeasurementCanonicalUnit::Meters);
  case ReviewMeasurementCanonicalUnit::SquareMeters:
  case ReviewMeasurementCanonicalUnit::SquareRendererUnits:
    return MeasurementMagnitudeLabel(annotation.canonicalValue, renderer::GetMeasurementAreaDisplayUnits(
        unit, annotation.canonicalUnit == ReviewMeasurementCanonicalUnit::SquareMeters));
  case ReviewMeasurementCanonicalUnit::CubicMeters:
  case ReviewMeasurementCanonicalUnit::CubicRendererUnits:
    return MeasurementMagnitudeLabel(annotation.canonicalValue, renderer::GetMeasurementVolumeDisplayUnits(
        unit, annotation.canonicalUnit == ReviewMeasurementCanonicalUnit::CubicMeters));
  case ReviewMeasurementCanonicalUnit::Radians: {
    const bool radians = annotation.displayUnit == ReviewMeasurementDisplayUnit::Radians;
    char label[64];
    std::snprintf(label, sizeof(label), radians ? "%.6g rad" : "%.2f\xc2\xb0",
                  radians ? annotation.canonicalValue : glm::degrees(annotation.canonicalValue));
    return label;
  }
  }
  return "Unavailable";
}
} // namespace

renderer::MeasurementSnapKind GuiManager::measureSnapMode() const {
  const auto mode = measurementDraftMode();
  if (mode == MeasurementMode::SurfaceSelection || mode == MeasurementMode::Thickness)
    return MeasurementSnapKind::HitPoint;
  if (mode == MeasurementMode::EdgeAngle)
    return MeasurementSnapKind::Edge;
  if (mode == MeasurementMode::FaceAngle)
    return MeasurementSnapKind::FaceInterior;
  if (mode == MeasurementMode::Circle)
    return measurementCircleSnapMode_;
  return measureSnapMode_;
}

float GuiManager::measureSnapRadiusPixels() const {
  return measureSnapRadiusPixels_;
}

bool GuiManager::measurementSelectsSurfaces() const {
  return measurementDraftMode() == MeasurementMode::SurfaceSelection;
}

bool GuiManager::measurementProbesThickness() const {
  return measurementDraftMode() == MeasurementMode::Thickness;
}

const MeasurementThicknessControls &GuiManager::measurementThicknessControls() const {
  return measurementThicknessControls_;
}

void GuiManager::setMeasurementThicknessPreview(MeasurementThicknessPreview preview) {
  if (measurementProbesThickness())
    measurementThicknessPreview_ = std::move(preview);
}

void GuiManager::invalidateMeasurementThicknessPreview() {
  measurementThicknessPreview_.reset();
}

std::optional<double> GuiManager::measurementDeclaredScale() const {
  return measurementProbesThickness() && measurementEditingIndex_ ? measurementEditDeclaredScale_
                                                                 : declaredMeasurementScale_;
}

const SurfaceSelectionControls &GuiManager::surfaceSelectionControls() const {
  return surfaceSelectionControls_;
}

std::optional<SurfaceSelectionAction> GuiManager::consumeSurfaceSelectionAction() {
  return std::exchange(surfaceSelectionAction_, std::nullopt);
}

std::optional<SurfaceMeasurementAnnotationRequest> GuiManager::consumeSurfaceAnnotationRequest() {
  return std::exchange(surfaceAnnotationRequest_, std::nullopt);
}

std::optional<uint32_t> GuiManager::consumeSurfaceAnnotationSelectionRequest() {
  return std::exchange(surfaceAnnotationSelectionRequest_, std::nullopt);
}

const util::ReviewMeasurement* GuiManager::measurementAnnotation(uint32_t id) const {
  const auto saved = std::ranges::find_if(savedMeasurements_, [id](const auto& entry) {
    return entry.record.id == id;
  });
  return saved == savedMeasurements_.end() ? nullptr : &saved->record;
}

void GuiManager::cancelSurfaceAnnotationRebind() {
  surfaceAnnotationRebindId_.reset();
  surfaceAnnotationRequest_.reset();
  surfaceAnnotationSelectionRequest_.reset();
}

void GuiManager::beginSurfaceAnnotationRebind(const util::ReviewMeasurement& record) {
  circleBoundaryRebindId_.reset();
  surfaceAnnotationRebindId_ = record.id;
  if (record.status == util::ReviewMeasurementStatus::Verified)
    surfaceAnnotationSelectionRequest_ = record.id;
  else
    surfaceAnnotationSelectionRequest_.reset();
  measurementMode_ = MeasurementMode::SurfaceSelection;
  surfaceSelectionControls_.operation = SurfaceSelectionOperation::Replace;
  surfaceProjection_ = static_cast<renderer::MeasurementAreaPlane>(record.plane);
  declaredMeasurementScale_ = record.calibrationStatus == util::ReviewMeasurementCalibrationStatus::Declared
      ? record.metersPerRendererUnit : std::nullopt;
  measurementScaleInput_ = record.metersPerRendererUnit.value_or(1.0);
  surfaceSelectionControls_.regionMode = record.regionBox ? renderer::MeasurementRegionMode::Box
                                                          : renderer::MeasurementRegionMode::Click;
  if (record.regionBox) {
    const auto& box = *record.regionBox;
    setMeasurementRegionBox({
        .center = {box.center[0], box.center[1], box.center[2]},
        .rotationDegrees = {box.rotationDegrees[0], box.rotationDegrees[1], box.rotationDegrees[2]},
        .dimensions = {box.dimensions[0], box.dimensions[1], box.dimensions[2]}});
  }
  surfaceSelectionAction_ = SurfaceSelectionAction::Clear;
  measurementToolChange_ = ViewportTool::Measure;
}

void GuiManager::drawSurfaceAnnotationButton(util::ReviewMeasurementKind kind, const char* label) {
  if (surfaceAnnotationRebindId_) {
    const auto* original = measurementAnnotation(*surfaceAnnotationRebindId_);
    if (!original || original->kind != kind) return;
  }
  ImGui::PushID(static_cast<int>(kind));
  ImGui::BeginDisabled(surfaceAnnotationRequest_.has_value());
  if (ImGui::SmallButton(surfaceAnnotationRebindId_ ? "Update annotation" : label)) {
    using Plane = util::ReviewMeasurementPlane;
    const auto plane = kind == util::ReviewMeasurementKind::SurfaceArea
        ? static_cast<Plane>(surfaceProjection_) : Plane::AsDrawn;
    surfaceAnnotationRequest_ = SurfaceMeasurementAnnotationRequest{
        kind, plane, static_cast<util::ReviewMeasurementDisplayUnit>(measurementDisplayUnit_),
        declaredMeasurementScale_, surfaceAnnotationRebindId_};
  }
  ImGui::EndDisabled();
  ImGui::PopID();
}

void GuiManager::setSurfaceSelectionSummary(SurfaceSelectionSummary summary) {
  surfaceSelectionSummary_ = std::move(summary);
}

void GuiManager::setMeasurementCircleBoundaries(std::vector<MeasurementCircleBoundary> boundaries,
                                                 std::string diagnostic) {
  size_t selected = 0;
  if (!measurementCircleBoundaries_.empty()) {
    const auto &previous = measurementCircleBoundaries_[selectedMeasurementCircleBoundary_];
    const auto same = std::ranges::find(boundaries, previous.label, &MeasurementCircleBoundary::label);
    if (same != boundaries.end())
      selected = static_cast<size_t>(same - boundaries.begin());
  }
  measurementCircleBoundaries_ = std::move(boundaries);
  measurementCircleBoundaryDiagnostic_ = std::move(diagnostic);
  selectedMeasurementCircleBoundary_ = selected;
  measurementCircleBoundaryDeclaredScale_ = declaredMeasurementScale_;
}

void GuiManager::setMeasurementRegionBox(renderer::MeasurementRegionBox box) {
  const auto &previous = surfaceSelectionControls_.regionBox;
  if (box.center == previous.center && box.rotationDegrees == previous.rotationDegrees &&
      box.dimensions == previous.dimensions)
    return;
  if (!renderer::MeasurementRegionBoxAxes(box))
    return;
  surfaceSelectionControls_.regionBox = box;
  invalidateMeasurementBoxResult();
}

void GuiManager::setMeasurementBoxResult(MeasurementBoxSummary summary) {
  measurementBoxSummary_ = std::move(summary);
  measurementBoxResultStale_ = false;
}

void GuiManager::invalidateMeasurementBoxResult() {
  if (measurementBoxSummary_) {
    measurementBoxSummary_.reset();
    measurementBoxResultStale_ = true;
  }
}

bool GuiManager::showsMeasurementBoxPreview() const {
  return surfaceSelectionControls_.regionMode == renderer::MeasurementRegionMode::Box &&
         measurementBoxSummary_ && measurementBoxSummary_->state != MeasurementBoxResultState::Invalid;
}

glm::dvec4 GuiManager::measurementRegionFramebufferBounds(
    const GuiPanelBounds &clipBounds, glm::dvec2 framebufferExtent) const {
  const auto positiveExtent = [](double value) {
    return std::isfinite(value) ? std::max(0.0, value) : 0.0;
  };
  const glm::dvec2 extent(positiveExtent(framebufferExtent.x), positiveExtent(framebufferExtent.y));
  const glm::dvec4 fullBounds(0.0, 0.0, extent.x, extent.y);
  if (!ImGui::GetCurrentContext() || !std::isfinite(clipBounds.position.x) ||
      !std::isfinite(clipBounds.position.y) || !std::isfinite(clipBounds.size.x) ||
      !std::isfinite(clipBounds.size.y) || clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return fullBounds;

  const auto *viewport = ImGui::GetMainViewport();
  if (!viewport || !std::isfinite(viewport->Pos.x) || !std::isfinite(viewport->Pos.y) ||
      !std::isfinite(viewport->Size.x) || !std::isfinite(viewport->Size.y) ||
      viewport->Size.x <= 0.0f || viewport->Size.y <= 0.0f)
    return fullBounds;

  const glm::dvec2 start = glm::dvec2(clipBounds.position) - glm::dvec2(viewport->Pos.x, viewport->Pos.y);
  const glm::dvec2 scale = extent / glm::dvec2(viewport->Size.x, viewport->Size.y);
  const auto min = glm::clamp(start * scale, glm::dvec2(0.0), extent);
  const auto max = glm::clamp((start + glm::dvec2(clipBounds.size)) * scale, glm::dvec2(0.0), extent);
  return max.x > min.x && max.y > min.y ? glm::dvec4(min, max) : fullBounds;
}

void GuiManager::setMeasurementSceneScale(
    std::optional<double> metersPerRendererUnit) {
  measurementSceneScale_ = metersPerRendererUnit;
}

void GuiManager::updateMeasurementCandidate(
    std::optional<MeasurementCandidate> candidate) {
  if (candidate && !FiniteMeasurementPosition(candidate->worldPosition))
    candidate.reset();
  measurementCandidate_ = std::move(candidate);
}

void GuiManager::setMeasurementCandidateAnnotationSource(std::optional<util::ReviewMeasurementAnchorSource> source) {
  if (measurementCandidate_)
    measurementCandidate_->annotationSource = std::move(source);
}

bool GuiManager::commitMeasurementCandidate() {
  if (!measurementCandidate_ || measurementProbesThickness())
    return false;
  if (measurementDraftMode() == MeasurementMode::PlanarArea)
    return setPlanarAreaVertex({*measurementCandidate_, true}, planarMovingVertex_);
  return setMeasurementAnchor({*measurementCandidate_, true}, measurementMovingAnchor_);
}

GuiManager::MeasurementMode GuiManager::measurementDraftMode() const {
  if (!measurementEditingIndex_)
    return measurementMode_;
  const auto kind = savedMeasurements_[*measurementEditingIndex_].record.kind;
  if (kind == ReviewMeasurementKind::Circle)
    return MeasurementMode::Circle;
  if (kind == ReviewMeasurementKind::Thickness)
    return MeasurementMode::Thickness;
  return kind == ReviewMeasurementKind::PlanarArea ? MeasurementMode::PlanarArea : static_cast<MeasurementMode>(kind);
}

bool GuiManager::isAngleMeasurement(MeasurementMode mode) {
  return mode == MeasurementMode::PointAngle || mode == MeasurementMode::EdgeAngle ||
         mode == MeasurementMode::FaceAngle;
}

size_t GuiManager::measurementMinimumPointCount(MeasurementMode mode) {
  return mode == MeasurementMode::PointAngle || mode == MeasurementMode::Circle ? 3 : 2;
}

std::string GuiManager::measurementAnchorLabel(MeasurementMode mode, size_t index) {
  switch (mode) {
  case MeasurementMode::TwoPoint: return index == 0 ? "Start" : "End";
  case MeasurementMode::Chained: return "Point " + std::to_string(index + 1);
  case MeasurementMode::PointAngle: return std::array{"A", "B (vertex)", "C"}[index];
  case MeasurementMode::EdgeAngle: return index == 0 ? "Edge A" : "Edge B";
  case MeasurementMode::FaceAngle: return index == 0 ? "Face A" : "Face B";
  case MeasurementMode::SurfaceSelection: return "Face";
  case MeasurementMode::PlanarArea: return "Vertex " + std::to_string(index + 1);
  case MeasurementMode::Circle: return "Rim point " + std::to_string(index + 1);
  case MeasurementMode::Thickness: return index == 0 ? "Entry" : "Exit";
  }
  return {};
}

const char *GuiManager::measurementAngleDescription(MeasurementMode mode) {
  switch (mode) {
  case MeasurementMode::PointAngle: return "Interior angle at B (0 to 180 degrees)";
  case MeasurementMode::EdgeAngle: return "Smaller angle between edge directions (0 to 90 degrees)";
  case MeasurementMode::FaceAngle: return "Smaller angle between face normals (0 to 90 degrees)";
  default: return "";
  }
}

bool GuiManager::canPlaceMeasurementPoint() const {
  const auto mode = measurementDraftMode();
  if (mode == MeasurementMode::PlanarArea)
    return planarMovingVertex_ || !planarOutline_.loops[planarOutline_.activeLoop].closed;
  if (mode == MeasurementMode::Circle)
    return measurementMovingAnchor_ || measurementPoints_.size() < util::kMaxReviewMeasurementCircleSamples;
  return mode != MeasurementMode::SurfaceSelection && mode != MeasurementMode::Thickness &&
         (measurementMovingAnchor_ || mode == MeasurementMode::Chained ||
          measurementPoints_.size() < measurementMinimumPointCount(mode));
}

bool GuiManager::setMeasurementAnchor(MeasurementAnchor anchor,
                                      std::optional<size_t> replacement) {
  const auto mode = measurementDraftMode();
  if (!FiniteMeasurementPosition(anchor.point.worldPosition) ||
      (mode == MeasurementMode::Circle && (!anchor.fromGeometry || !IsCircleRimSnap(anchor.point.kind))) ||
      (mode == MeasurementMode::EdgeAngle && !anchor.point.worldEdge) ||
      (mode == MeasurementMode::FaceAngle && !anchor.point.worldFace))
    return false;
  anchor.status = anchor.point.annotationSource ? ReviewMeasurementStatus::Verified : ReviewMeasurementStatus::Unverified;
  if (replacement) {
    if (*replacement >= measurementPoints_.size())
      return false;
    measurementNumericEdit_ = anchor.point.worldPosition;
    measurementPoints_[*replacement] = std::move(anchor);
    measurementSelectedAnchor_ = replacement;
    measurementMovingAnchor_.reset();
    return true;
  }
  if (!canPlaceMeasurementPoint() || measurementMovingAnchor_)
    return false;
  measurementPoints_.push_back(std::move(anchor));
  return true;
}

bool GuiManager::undoMeasurementPoint() {
  if (measurementProbesThickness() && measurementThicknessPreview_) {
    invalidateMeasurementThicknessPreview();
    statusMessage_ = "Cleared thickness probe";
    return true;
  }
  if (measurementDraftMode() == MeasurementMode::PlanarArea) {
    if (planarHistory_.empty() || planarMovingVertex_)
      return false;
    planarOutline_ = std::move(planarHistory_.back());
    planarHistory_.pop_back();
    planarResult_.reset();
    resetPlanarVertexSelection();
    statusMessage_ = "Undid planar outline edit";
    return true;
  }
  if (measurementPoints_.empty() || measurementMovingAnchor_)
    return false;
  if (measurementSelectedAnchor_ == measurementPoints_.size() - 1)
    measurementSelectedAnchor_.reset();
  measurementPoints_.pop_back();
  statusMessage_ = "Removed last measurement point";
  return true;
}

renderer::MeasurementScale GuiManager::measurementDraftScale(
    const MeasurementCandidate *prospective) const {
  std::vector<renderer::MeasurementPointUnits> points;
  points.reserve(measurementPoints_.size() + static_cast<size_t>(prospective && !measurementMovingAnchor_));
  for (size_t index = 0; index < measurementPoints_.size(); ++index) {
    const auto &anchor = measurementPoints_[index];
    if (prospective && measurementMovingAnchor_ == index)
      points.push_back({true, prospective->metersPerRendererUnit});
    else
      points.push_back({anchor.fromGeometry, anchor.point.metersPerRendererUnit});
  }
  if (prospective && !measurementMovingAnchor_)
    points.push_back({true, prospective->metersPerRendererUnit});
  if (measurementEditingIndex_) {
    const auto scale = AnnotationScale(savedMeasurements_[*measurementEditingIndex_].record);
    // Preserve the saved calibration for all-coordinate paths. New geometry
    // still participates in the scale checks, including incompatibility.
    const auto sceneScale = scale.status == MeasurementUnitStatus::Known
        ? scale.metersPerRendererUnit : std::nullopt;
    return renderer::ResolveMeasurementScale(points, sceneScale, measurementEditDeclaredScale_);
  }
  return renderer::ResolveMeasurementScale(points, measurementSceneScale_, declaredMeasurementScale_);
}

std::optional<renderer::ViewportRulerDistance> GuiManager::measureDraftPath(double unitsToMeters) const {
  if (measurementPoints_.size() < 2)
    return std::nullopt;
  std::vector<glm::dvec3> positions;
  positions.reserve(measurementPoints_.size());
  for (const auto &anchor : measurementPoints_)
    positions.push_back(anchor.point.worldPosition);
  return renderer::MeasureViewportRuler(positions, unitsToMeters);
}

std::optional<renderer::ViewportMeasurementAngle> GuiManager::measureAngle(
    MeasurementMode mode, std::span<const MeasurementCandidate> points) {
  if (points.size() != measurementMinimumPointCount(mode))
    return std::nullopt;
  if (mode == MeasurementMode::PointAngle)
    return renderer::MeasureViewportPointAngle(points[0].worldPosition, points[1].worldPosition,
                                               points[2].worldPosition);
  if (mode == MeasurementMode::EdgeAngle && points[0].worldEdge && points[1].worldEdge)
    return renderer::MeasureViewportEdgeAngle(*points[0].worldEdge, *points[1].worldEdge);
  if (mode == MeasurementMode::FaceAngle && points[0].worldFace && points[1].worldFace)
    return renderer::MeasureViewportFaceAngle(*points[0].worldFace, *points[1].worldFace);
  return std::nullopt;
}

std::optional<renderer::ViewportMeasurementAngle> GuiManager::measureDraftAngle() const {
  const auto mode = measurementDraftMode();
  const size_t count = measurementPoints_.size();
  if (count != measurementMinimumPointCount(mode))
    return std::nullopt;
  std::array<MeasurementCandidate, 3> points;
  for (size_t index = 0; index < count; ++index)
    points[index] = measurementPoints_[index].point;
  return measureAngle(mode, std::span{points}.first(count));
}

std::string GuiManager::angleValueLabel(double radians) {
  char label[32];
  std::snprintf(label, sizeof(label), "%.2f\xc2\xb0", glm::degrees(radians));
  return label;
}

bool GuiManager::canFinishMeasurement() const {
  const auto mode = measurementDraftMode();
  if (mode == MeasurementMode::Thickness) {
    if (!measurementThicknessPreview_ || !measurementThicknessPreview_->distanceWorld ||
        !measurementThicknessPreview_->entry || !measurementThicknessPreview_->exit ||
        !measurementThicknessPreview_->annotation)
      return false;
    const auto &record = *measurementThicknessPreview_->annotation;
    return record.kind == ReviewMeasurementKind::Thickness && record.thickness && record.anchors.size() == 2 &&
        record.status == ReviewMeasurementStatus::Verified && std::isfinite(record.canonicalValue) && record.canonicalValue > 0.0;
  }
  if (measurementEditObservationChanged_ || measurementMovingAnchor_ ||
      measurementPoints_.size() < measurementMinimumPointCount(mode) ||
      std::ranges::any_of(measurementPoints_, [](const auto &anchor) { return MeasurementNeedsRebind(anchor.status); }))
    return false;
  if (mode != MeasurementMode::Circle)
    return true;
  const auto fit = measureDraftCircle();
  return fit.valid() && std::isfinite(2.0 * fit.radius * measurementDraftScale().metersPerRendererUnit.value_or(1.0));
}

renderer::ViewportMeasurementCircle GuiManager::measureDraftCircle() const {
  std::vector<glm::dvec3> positions;
  positions.reserve(measurementPoints_.size());
  for (const auto &anchor : measurementPoints_)
    positions.push_back(anchor.point.worldPosition);
  return renderer::FitViewportMeasurementCircle(positions);
}

bool GuiManager::finishMeasurement() {
  const auto mode = measurementDraftMode();
  if (mode == MeasurementMode::PlanarArea) {
    closePlanarAreaLoop();
    return false; // The viewport remains in Measure for holes and adjustments.
  }
  if (mode == MeasurementMode::SurfaceSelection || !canFinishMeasurement())
    return false;

  if (mode == MeasurementMode::Thickness) {
    auto record = *measurementThicknessPreview_->annotation;
    if (measurementEditingIndex_) {
      const auto &saved = savedMeasurements_[*measurementEditingIndex_].record;
      record.id = saved.id;
      record.name = saved.name;
      record.visible = saved.visible;
    }
    record.displayUnit = static_cast<ReviewMeasurementDisplayUnit>(
        measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_);
    if (!saveMeasurementAnnotation(std::move(record), measurementEditingIndex_))
      return false;
    clearMeasurementDraft();
    return true;
  }

  ReviewMeasurement record = measurementEditingIndex_ ? savedMeasurements_[*measurementEditingIndex_].record : ReviewMeasurement{};
  record.kind = mode == MeasurementMode::Circle ? ReviewMeasurementKind::Circle : static_cast<ReviewMeasurementKind>(mode);
  if (isAngleMeasurement(mode)) {
    const auto angle = measureDraftAngle();
    if (!angle) {
      statusMessage_ = "Replace the coincident or degenerate angle pick";
      return false;
    }
    record.canonicalUnit = ReviewMeasurementCanonicalUnit::Radians;
    record.canonicalValue = angle->radians;
    if (!measurementEditingIndex_)
      record.displayUnit = ReviewMeasurementDisplayUnit::Degrees;
  } else {
    const auto scale = measurementDraftScale();
    const double factor = scale.metersPerRendererUnit.value_or(1.0);
    if (mode == MeasurementMode::Circle) {
      const auto fit = measureDraftCircle();
      record.canonicalValue = 2.0 * fit.radius * factor;
      record.circle = util::ReviewMeasurementCircle{
          .center = MeasurementStoragePoint(fit.center), .axis = MeasurementStoragePoint(fit.axis),
          .radius = fit.radius, .radialRms = fit.radialRms, .radialMaximum = fit.radialMaximum,
          .planarityMaximum = fit.planarityMaximum, .radialTolerance = fit.radialTolerance,
          .planarityTolerance = fit.planarityTolerance, .coverageDegrees = fit.coverageDegrees,
          .sampleCount = static_cast<uint32_t>(fit.sampleCount)};
    } else {
      const auto path = measureDraftPath(factor);
      if (!path) {
        statusMessage_ = "Measurement coordinates or scale exceed the supported range";
        return false;
      }
      const auto &value = mode == MeasurementMode::Chained ? path->total : path->endpointSpan;
      record.canonicalValue = value.distance;
      record.horizontalDistance = value.horizontalDistance;
      record.elevationDelta = value.elevationDelta;
    }
    record.canonicalUnit = scale.metersPerRendererUnit ? ReviewMeasurementCanonicalUnit::Meters
                                                     : ReviewMeasurementCanonicalUnit::RendererUnits;
    record.calibrationStatus = static_cast<util::ReviewMeasurementCalibrationStatus>(scale.status);
    record.metersPerRendererUnit = scale.metersPerRendererUnit;
    record.displayUnit = static_cast<ReviewMeasurementDisplayUnit>(
        measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_);
  }
  record.anchors.clear();
  record.anchors.reserve(measurementPoints_.size());
  for (const auto &anchor : measurementPoints_)
    record.anchors.push_back(AnnotationAnchor(anchor.point, anchor.fromGeometry, anchor.status));
  record.status = AnnotationAnchorStatus(record.anchors);
  if (!saveMeasurementAnnotation(std::move(record), measurementEditingIndex_))
    return false;
  clearMeasurementDraft();
  return true;
}

bool GuiManager::appendMeasurementAnnotation(ReviewMeasurement record, std::optional<uint32_t> replaceId) {
  if (!std::isfinite(record.canonicalValue) || record.canonicalValue < 0.0)
    return false;
  std::optional<size_t> replacement;
  if (replaceId) {
    if (record.status != ReviewMeasurementStatus::Verified)
      return false;
    const auto entry = std::ranges::find_if(savedMeasurements_, [&](const auto &saved) {
      return saved.record.id == *replaceId && saved.record.kind == record.kind;
    });
    if (entry == savedMeasurements_.end())
      return false;
    replacement = static_cast<size_t>(entry - savedMeasurements_.begin());
    record.id = entry->record.id;
    record.name = entry->record.name;
    record.visible = entry->record.visible;
    record.displayUnit = entry->record.displayUnit;
  }
  return saveMeasurementAnnotation(std::move(record), replacement);
}

void GuiManager::reserveMeasurementAnnotationIdsThrough(uint32_t largest) {
  reservedMeasurementIdFloor_ = static_cast<uint64_t>(largest) + 1;
}

bool GuiManager::saveMeasurementAnnotation(ReviewMeasurement record, std::optional<size_t> replacement) {
  const auto nextId = std::max(nextMeasurementId_, reservedMeasurementIdFloor_);
  if (!replacement && nextId > std::numeric_limits<uint32_t>::max()) {
    statusMessage_ = "This review has no available measurement IDs.";
    return false;
  }
  rememberMeasurementAnnotationEdit();
  if (replacement) {
    auto &saved = savedMeasurements_[*replacement];
    saved = {std::move(record), measurementAnnotationRevision_};
    selectedMeasurement_ = replacement;
    statusMessage_ = "Updated " + saved.record.name;
  } else {
    record.id = static_cast<uint32_t>(nextId);
    nextMeasurementId_ = nextId + 1;
    if (record.name.empty()) {
      const char *prefix = record.kind == ReviewMeasurementKind::Circle ? "Fitted circle "
          : record.kind == ReviewMeasurementKind::Thickness ? "Local thickness " : "Measurement ";
      record.name = prefix + std::to_string(record.id);
    }
    statusMessage_ = "Saved " + record.name;
    savedMeasurements_.push_back({std::move(record), measurementAnnotationRevision_});
    selectedMeasurement_ = savedMeasurements_.size() - 1;
  }
  return true;
}

void GuiManager::clearMeasurementDraft() {
  if (planarAreaBeforeAnnotationEdit_) {
    planarOutline_ = std::move(planarAreaBeforeAnnotationEdit_->outline);
    planarHistory_ = std::move(planarAreaBeforeAnnotationEdit_->history);
    planarAreaBeforeAnnotationEdit_.reset();
    planarResult_.reset();
    resetPlanarVertexSelection();
  }
  measurementPoints_.clear();
  measurementMovingAnchor_.reset();
  measurementSelectedAnchor_.reset();
  measurementNumericAppend_ = glm::dvec3(0.0);
  measurementNumericEdit_ = glm::dvec3(0.0);
  measurementFocus_ = MeasurementFocus::None;
  measurementEditingIndex_.reset();
  measurementEditObservationChanged_ = false;
  measurementEditDeclaredScale_.reset();
  measurementEditDisplayUnit_ = measurementDisplayUnit_;
  measurementEditScaleInput_ = 1.0;
  measurementCandidate_.reset();
  invalidateMeasurementThicknessPreview();
}

void GuiManager::editSavedMeasurement(size_t index) {
  if (!measurementPoints_.empty() || measurementEditingIndex_ || index >= savedMeasurements_.size())
    return;
  const auto &record = savedMeasurements_[index].record;
  if (record.kind == ReviewMeasurementKind::Thickness) {
    beginMeasurementThicknessProbe(index, true);
    return;
  }
  if (record.kind == ReviewMeasurementKind::PlanarArea) {
    editPlanarAreaAnnotation(index);
    return;
  }
  const bool rimCircle = record.kind == ReviewMeasurementKind::Circle && record.circle && !IsBoundaryCircle(record);
  if ((record.kind > ReviewMeasurementKind::FaceAngle && !rimCircle) || record.anchors.empty())
    return;
  const auto mode = rimCircle ? MeasurementMode::Circle : static_cast<MeasurementMode>(record.kind);
  if (rimCircle ? record.anchors.size() < measurementMinimumPointCount(mode) ||
                      record.anchors.size() > util::kMaxReviewMeasurementCircleSamples
                : mode != MeasurementMode::Chained && record.anchors.size() != measurementMinimumPointCount(mode))
    return;
  clearMeasurementDraft();
  measurementPoints_.reserve(record.anchors.size());
  for (const auto &anchor : record.anchors)
    measurementPoints_.push_back({AnnotationCandidate(anchor), anchor.fromGeometry, anchor.status});
  if (MeasurementNeedsRebind(record.status) && std::ranges::none_of(measurementPoints_, [](const auto &anchor) {
        return MeasurementNeedsRebind(anchor.status);
      })) {
    measurementPoints_.front().status = record.status;
  }
  measurementEditingIndex_ = index;
  const auto scale = AnnotationScale(record);
  if (scale.status == MeasurementUnitStatus::Declared)
    measurementEditDeclaredScale_ = scale.metersPerRendererUnit;
  measurementEditScaleInput_ = scale.metersPerRendererUnit.value_or(1.0);
  measurementEditDisplayUnit_ = RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_);
  const auto unresolved = std::ranges::find_if(measurementPoints_, [](const auto &anchor) {
    return MeasurementNeedsRebind(anchor.status);
  });
  measurementSelectedAnchor_ = unresolved == measurementPoints_.end() ? measurementPoints_.size() - 1
      : static_cast<size_t>(unresolved - measurementPoints_.begin());
  measurementNumericEdit_ = measurementPoints_[*measurementSelectedAnchor_].point.worldPosition;
}

std::vector<ReviewMeasurement> GuiManager::measurementAnnotations() const {
  std::vector<ReviewMeasurement> records;
  records.reserve(savedMeasurements_.size());
  for (const auto &saved : savedMeasurements_)
    records.push_back(saved.record);
  return records;
}

bool GuiManager::openMeasurementAnnotation(uint32_t id) {
  if (measurementEditingIndex_) return false;
  const auto saved = std::ranges::find_if(savedMeasurements_, [&](const auto& entry) { return entry.record.id == id; });
  if (saved == savedMeasurements_.end()) return false;
  selectedMeasurement_ = static_cast<size_t>(saved - savedMeasurements_.begin());
  measurementsVisible_ = true;
  measurementsFocusRequested_ = true;
  measurementFocus_ = MeasurementFocus::Annotation;
  return true;
}

void GuiManager::restoreMeasurementAnnotations(std::span<const ReviewMeasurement> records) {
  clearMeasurementDraft();
  cancelSurfaceAnnotationRebind();
  circleBoundaryRebindId_.reset();
  ++measurementAnnotationRevision_;
  savedMeasurements_.clear();
  savedMeasurements_.reserve(records.size());
  nextMeasurementId_ = 1;
  for (const auto &record : records) {
    savedMeasurements_.push_back({record, measurementAnnotationRevision_});
    nextMeasurementId_ = std::max(nextMeasurementId_, static_cast<uint64_t>(record.id) + 1);
  }
  selectedMeasurement_ = records.empty() ? std::nullopt : std::optional<size_t>{0};
  measurementAnnotationNameId_.reset();
  measurementAnnotationUndo_.clear();
  measurementAnnotationRedo_.clear();
}

void GuiManager::updateMeasurementAnnotationObservations(std::span<const ReviewMeasurement> records) {
  for (const auto &observation : records) {
    const auto saved = std::ranges::find_if(savedMeasurements_, [&](const auto &entry) {
      return entry.record.id == observation.id && entry.record.kind == observation.kind;
    });
    if (saved == savedMeasurements_.end())
      continue;
    if (measurementEditingIndex_ == static_cast<size_t>(saved - savedMeasurements_.begin())) {
      measurementEditObservationChanged_ |= saved->record.status != observation.status ||
          saved->record.circle != observation.circle ||
          !std::ranges::equal(saved->record.anchors, observation.anchors, [](const auto &a, const auto &b) {
            return a.status == b.status && a.worldPosition == b.worldPosition && a.worldEdge == b.worldEdge &&
                   a.worldFace == b.worldFace && a.metersPerRendererUnit == b.metersPerRendererUnit;
          });
    }
    ApplyMeasurementAnnotationObservation(saved->record, observation);
  }
}

void GuiManager::rememberMeasurementAnnotationEdit() {
  constexpr size_t maxUndoSteps = 32;
  if (measurementAnnotationUndo_.size() == maxUndoSteps)
    measurementAnnotationUndo_.erase(measurementAnnotationUndo_.begin());
  measurementAnnotationUndo_.push_back(savedMeasurements_);
  measurementAnnotationRedo_.clear();
  ++measurementAnnotationRevision_;
}

void GuiManager::stepMeasurementAnnotationHistory(bool redo) {
  auto &history = redo ? measurementAnnotationRedo_ : measurementAnnotationUndo_;
  auto &opposite = redo ? measurementAnnotationUndo_ : measurementAnnotationRedo_;
  if (history.empty() || measurementEditingIndex_)
    return;
  const auto selectedId = selectedMeasurement_ ? savedMeasurements_[*selectedMeasurement_].record.id : 0;
  auto restored = std::move(history.back());
  history.pop_back();
  for (auto &saved : restored) {
    const auto observed = std::ranges::find_if(savedMeasurements_, [&](const auto &current) {
      return current.record.id == saved.record.id && current.bindingRevision == saved.bindingRevision;
    });
    if (observed != savedMeasurements_.end()) {
      ApplyMeasurementAnnotationObservation(saved.record, observed->record);
    } else {
      // Reinstated anchor bindings need a new observation against this scene.
      if (saved.record.status == ReviewMeasurementStatus::Verified)
        saved.record.status = ReviewMeasurementStatus::Unverified;
      for (auto &anchor : saved.record.anchors)
        if (anchor.status == ReviewMeasurementStatus::Verified) anchor.status = ReviewMeasurementStatus::Unverified;
    }
  }
  opposite.push_back(std::move(savedMeasurements_));
  savedMeasurements_ = std::move(restored);
  const auto selected = std::ranges::find_if(savedMeasurements_, [&](const auto &saved) { return saved.record.id == selectedId; });
  selectedMeasurement_ = selected == savedMeasurements_.end() ? std::nullopt
      : std::optional{static_cast<size_t>(selected - savedMeasurements_.begin())};
  measurementAnnotationNameId_.reset();
  ++measurementAnnotationRevision_;
}

void GuiManager::cancelMeasurement() {
  if (measurementDraftMode() == MeasurementMode::PlanarArea) {
    if (planarMovingVertex_) {
      statusMessage_ = "Cancelled planar vertex replacement";
    } else if (measurementEditingIndex_) {
      clearMeasurementDraft();
      statusMessage_ = "Cancelled planar annotation edit";
    }
    planarMovingVertex_.reset();
    measurementCandidate_.reset();
    return;
  }
  statusMessage_ = measurementEditingIndex_ ? "Cancelled measurement edit" : "Cancelled measurement";
  clearMeasurementDraft();
}

void GuiManager::resetMeasurements(bool keepAnnotations) {
  clearMeasurementDraft();
  cancelSurfaceAnnotationRebind();
  circleBoundaryRebindId_.reset();
  setMeasurementCircleBoundaries({});
  measurementToolChange_.reset();
  measurementSceneScale_.reset();
  declaredMeasurementScale_.reset();
  measurementScaleInput_ = 1.0;
  if (!keepAnnotations) {
    savedMeasurements_.clear();
    selectedMeasurement_.reset();
    nextMeasurementId_ = 1;
    measurementAnnotationUndo_.clear();
    measurementAnnotationRedo_.clear();
    measurementAnnotationNameId_.reset();
    measurementCsvExportRequest_.reset();
    ++measurementAnnotationRevision_;
  }
  surfaceSelectionAction_.reset();
  surfaceSelectionSummary_ = {};
  surfaceSelectionControls_.regionBox = {};
  measurementBoxSummary_.reset();
  measurementBoxResultStale_ = false;
  planarOutline_ = {};
  planarHistory_.clear();
  planarResult_.reset();
  planarNumericAppend_ = glm::dvec3(0.0);
  resetPlanarVertexSelection();
}

void GuiManager::rememberPlanarAreaEdit() {
  constexpr size_t maxUndoSteps = 32;
  if (planarHistory_.size() == maxUndoSteps)
    planarHistory_.erase(planarHistory_.begin());
  planarHistory_.push_back(planarOutline_);
  planarResult_.reset();
}

void GuiManager::resetPlanarVertexSelection() {
  planarSelectedVertex_.reset();
  planarMovingVertex_.reset();
  measurementCandidate_.reset();
}

bool GuiManager::closePlanarAreaLoop() {
  auto &loop = planarOutline_.loops[planarOutline_.activeLoop];
  if (loop.closed || loop.vertices.size() < 3 || planarMovingVertex_)
    return false;
  rememberPlanarAreaEdit();
  loop.closed = true;
  measurementCandidate_.reset();
  return true;
}

bool GuiManager::setPlanarAreaVertex(MeasurementAnchor anchor, std::optional<size_t> replacement) {
  if (!FiniteMeasurementPosition(anchor.point.worldPosition))
    return false;
  anchor.status = anchor.point.annotationSource ? ReviewMeasurementStatus::Verified : ReviewMeasurementStatus::Unverified;
  auto &loop = planarOutline_.loops[planarOutline_.activeLoop];
  if (replacement) {
    if (*replacement >= loop.vertices.size())
      return false;
    rememberPlanarAreaEdit();
    planarNumericEdit_ = anchor.point.worldPosition;
    loop.vertices[*replacement] = std::move(anchor);
    planarSelectedVertex_ = replacement;
    planarMovingVertex_.reset();
    return true;
  }
  if (loop.closed || planarMovingVertex_)
    return false;
  size_t vertexCount = 0;
  for (const auto &outlineLoop : planarOutline_.loops)
    vertexCount += outlineLoop.vertices.size();
  if (vertexCount >= util::kMaxReviewMeasurementPlanarVertices) {
    statusMessage_ = "The outline has reached the supported vertex limit";
    return false;
  }
  rememberPlanarAreaEdit();
  loop.vertices.push_back(std::move(anchor));
  return true;
}

const renderer::PlanarAreaResult *GuiManager::planarAreaResult() const {
  if (std::ranges::any_of(planarOutline_.loops, [](const auto &loop) { return !loop.closed; }))
    return nullptr;
  if (!planarResult_) {
    std::vector<std::vector<glm::dvec3>> positions(planarOutline_.loops.size());
    std::vector<std::span<const glm::dvec3>> loops;
    loops.reserve(positions.size());
    for (size_t index = 0; index < positions.size(); ++index) {
      auto &vertices = positions[index];
      vertices.reserve(planarOutline_.loops[index].vertices.size());
      for (const auto &anchor : planarOutline_.loops[index].vertices)
        vertices.push_back(anchor.point.worldPosition);
      loops.emplace_back(vertices);
    }
    planarResult_ = renderer::CalculateMeasurementPlanarArea(loops, planarOutline_.plane);
  }
  return &*planarResult_;
}

renderer::MeasurementScale GuiManager::planarAreaScale() const {
  std::vector<renderer::MeasurementPointUnits> points;
  for (const auto &loop : planarOutline_.loops)
    for (const auto &anchor : loop.vertices)
      points.push_back({anchor.fromGeometry, anchor.point.metersPerRendererUnit});
  if (measurementEditingIndex_) {
    const auto scale = AnnotationScale(savedMeasurements_[*measurementEditingIndex_].record);
    const auto sceneScale = scale.status == MeasurementUnitStatus::Known ? scale.metersPerRendererUnit : std::nullopt;
    return renderer::ResolveMeasurementScale(points, sceneScale, measurementEditDeclaredScale_);
  }
  return renderer::ResolveMeasurementScale(points, measurementSceneScale_, declaredMeasurementScale_);
}

bool GuiManager::hasPlanarAreaDraft() const {
  return std::ranges::any_of(planarOutline_.loops, [](const auto &loop) { return !loop.vertices.empty(); });
}

bool GuiManager::planarAreaNeedsRebind() const {
  return std::ranges::any_of(planarOutline_.loops, [](const auto &loop) {
    return std::ranges::any_of(loop.vertices, [](const auto &anchor) { return MeasurementNeedsRebind(anchor.status); });
  });
}

void GuiManager::editPlanarAreaAnnotation(size_t index) {
  const auto &record = savedMeasurements_[index].record;
  clearMeasurementDraft();
  planarAreaBeforeAnnotationEdit_.emplace(PlanarAreaDraftSnapshot{
      std::move(planarOutline_), std::move(planarHistory_)});
  planarOutline_ = {};
  planarHistory_.clear();
  planarResult_.reset();
  resetPlanarVertexSelection();
  planarOutline_.plane = static_cast<MeasurementAreaPlane>(record.plane);
  if (HasStoredPlanarOutline(record)) {
    planarOutline_.loops.clear();
    size_t index = 0;
    for (const auto count : record.loopVertexCounts) {
      auto &loop = planarOutline_.loops.emplace_back();
      loop.closed = true;
      loop.vertices.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        const auto &anchor = record.anchors[index++];
        loop.vertices.push_back({AnnotationCandidate(anchor), anchor.fromGeometry, anchor.status});
      }
    }
  }
  measurementEditingIndex_ = index;
  const auto scale = AnnotationScale(record);
  if (scale.status == MeasurementUnitStatus::Declared)
    measurementEditDeclaredScale_ = scale.metersPerRendererUnit;
  measurementEditScaleInput_ = scale.metersPerRendererUnit.value_or(1.0);
  measurementEditDisplayUnit_ = RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_);

  if (hasPlanarAreaDraft()) {
    if (MeasurementNeedsRebind(record.status) && !planarAreaNeedsRebind())
      planarOutline_.loops.front().vertices.front().status = record.status;
    for (size_t loopIndex = 0; loopIndex < planarOutline_.loops.size(); ++loopIndex) {
      const auto &vertices = planarOutline_.loops[loopIndex].vertices;
      const auto point = std::ranges::find_if(vertices, [](const auto &anchor) { return MeasurementNeedsRebind(anchor.status); });
      if (point == vertices.end())
        continue;
      planarOutline_.activeLoop = loopIndex;
      planarSelectedVertex_ = static_cast<size_t>(point - vertices.begin());
      planarNumericEdit_ = point->point.worldPosition;
      break;
    }
    if (!planarSelectedVertex_) {
      planarSelectedVertex_ = 0;
      planarNumericEdit_ = planarOutline_.loops.front().vertices.front().point.worldPosition;
    }
  }
}

bool GuiManager::savePlanarAreaAnnotation() {
  const auto *result = planarAreaResult();
  if (!result || result->error != renderer::PlanarAreaError::None || planarMovingVertex_ ||
      planarAreaNeedsRebind() || measurementEditObservationChanged_)
    return false;
  const auto scale = planarAreaScale();
  const double factor = scale.metersPerRendererUnit.value_or(1.0);
  const double value = result->area * factor * factor;
  if (!std::isfinite(value) || value <= 0.0) {
    statusMessage_ = "Area or calibration exceeds the supported range";
    return false;
  }
  ReviewMeasurement record = measurementEditingIndex_ ? savedMeasurements_[*measurementEditingIndex_].record : ReviewMeasurement{};
  record.kind = ReviewMeasurementKind::PlanarArea;
  record.plane = static_cast<util::ReviewMeasurementPlane>(planarOutline_.plane);
  record.displayUnit = static_cast<ReviewMeasurementDisplayUnit>(
      measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_);
  record.canonicalUnit = scale.metersPerRendererUnit ? ReviewMeasurementCanonicalUnit::SquareMeters
                                                    : ReviewMeasurementCanonicalUnit::SquareRendererUnits;
  record.canonicalValue = value;
  record.calibrationStatus = static_cast<util::ReviewMeasurementCalibrationStatus>(scale.status);
  record.metersPerRendererUnit = scale.metersPerRendererUnit;
  record.anchors.clear();
  record.loopVertexCounts.clear();
  for (const auto &loop : planarOutline_.loops) {
    record.loopVertexCounts.push_back(static_cast<uint32_t>(loop.vertices.size()));
    for (const auto &anchor : loop.vertices)
      record.anchors.push_back(AnnotationAnchor(anchor.point, anchor.fromGeometry, anchor.status));
  }
  record.status = AnnotationAnchorStatus(record.anchors);
  const bool editing = measurementEditingIndex_.has_value();
  if (!saveMeasurementAnnotation(std::move(record), measurementEditingIndex_))
    return false;
  clearMeasurementDraft();
  if (!editing) {
    // Keep the chosen projection, ready for the next outline.
    planarOutline_.loops.assign(1, {});
    planarOutline_.activeLoop = 0;
    planarHistory_.clear();
    planarResult_.reset();
    resetPlanarVertexSelection();
  }
  return true;
}

void GuiManager::beginCircleBoundaryRebind(const ReviewMeasurement &record) {
  cancelSurfaceAnnotationRebind();
  circleBoundaryRebindId_ = record.id;
  measurementMode_ = MeasurementMode::SurfaceSelection;
  measurementToolChange_ = ViewportTool::Measure;
}

void GuiManager::drawMeasurementCircleBoundaries() {
  ImGui::SeparatorText("Circular boundary");
  const auto *original = circleBoundaryRebindId_ ? measurementAnnotation(*circleBoundaryRebindId_) : nullptr;
  if (original && IsBoundaryCircle(*original)) {
    ImGui::TextWrapped("Choose a replacement boundary for %s.", original->name.c_str());
    if (ImGui::SmallButton("Cancel circle update")) {
      circleBoundaryRebindId_.reset();
      original = nullptr;
    }
  } else {
    circleBoundaryRebindId_.reset();
    original = nullptr;
  }
  const bool hasSelection = surfaceSelectionSummary_.faces != 0;
  ImGui::BeginDisabled(!hasSelection);
  if (ImGui::Button("Fit circular boundary"))
    surfaceSelectionAction_ = SurfaceSelectionAction::FitCircleBoundaries;
  ImGui::EndDisabled();
  if (!hasSelection)
    ImGui::TextWrapped("Select mesh faces that outline a closed rim.");
  if (!measurementCircleBoundaryDiagnostic_.empty())
    ImGui::TextWrapped("%s", measurementCircleBoundaryDiagnostic_.c_str());
  if (measurementCircleBoundaries_.empty())
    return;
  if (measurementCircleBoundaryDeclaredScale_ != declaredMeasurementScale_) {
    if (hasSelection && !surfaceSelectionAction_)
      surfaceSelectionAction_ = SurfaceSelectionAction::FitCircleBoundaries;
    ImGui::TextWrapped("Refitting the boundary with the current unit calibration.");
    return;
  }

  if (measurementCircleBoundaries_.size() > 1) {
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##SelectedCircleBoundary", measurementCircleBoundaries_[selectedMeasurementCircleBoundary_].label.c_str())) {
      for (size_t index = 0; index < measurementCircleBoundaries_.size(); ++index) {
        ImGui::PushID(static_cast<int>(index));
        if (ImGui::Selectable(measurementCircleBoundaries_[index].label.c_str(), selectedMeasurementCircleBoundary_ == index))
          selectedMeasurementCircleBoundary_ = index;
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
  } else {
    ImGui::TextWrapped("%s", measurementCircleBoundaries_.front().label.c_str());
  }
  const auto &boundary = measurementCircleBoundaries_[selectedMeasurementCircleBoundary_];
  const auto scale = boundary.annotation ? AnnotationScale(*boundary.annotation) : boundary.scale;
  const auto unit = original ? RulerDisplayUnit(original->displayUnit).value_or(measurementDisplayUnit_) : measurementDisplayUnit_;
  DrawCircleFitValues(boundary.fit, scale, unit, true);
  const bool canSave = boundary.fit.valid() && boundary.annotation && IsBoundaryCircle(*boundary.annotation) &&
      (!original || boundary.annotation->status == ReviewMeasurementStatus::Verified);
  ImGui::BeginDisabled(!canSave);
  if (ImGui::SmallButton(original ? "Update circle annotation" : "Save circle annotation")) {
    auto record = *boundary.annotation;
    record.displayUnit = static_cast<ReviewMeasurementDisplayUnit>(unit);
    if (appendMeasurementAnnotation(std::move(record), circleBoundaryRebindId_))
      circleBoundaryRebindId_.reset();
  }
  ImGui::EndDisabled();
  if (boundary.fit.valid() && !canSave)
    ImGui::TextWrapped("Saving this fit requires a verified source boundary.");
}

void GuiManager::drawSurfaceSelectionControls(bool active) {
  using renderer::MeasurementRegionBoxRule;
  using renderer::MeasurementRegionMode;
  using renderer::MeasurementRegionTarget;
  using renderer::MeasurementRegionVisibility;
  using renderer::MeasurementSurfaceFilter;
  using renderer::MeasurementSurfacePickMode;
  constexpr ImGuiTableFlags actionsFlags = ImGuiTableFlags_SizingStretchSame;
  if (surfaceAnnotationRebindId_) {
    const auto* original = measurementAnnotation(*surfaceAnnotationRebindId_);
    if (!original) {
      cancelSurfaceAnnotationRebind();
    } else {
      ImGui::TextWrapped("Editing %s", original->name.c_str());
      if (ImGui::SmallButton("Cancel annotation edit"))
        cancelSurfaceAnnotationRebind();
    }
  }
  int region = static_cast<int>(surfaceSelectionControls_.regionMode);
  if (ImGui::Combo("Region", &region, "Click\0Rectangle\0Lasso\0" "3D box\0"))
    surfaceSelectionControls_.regionMode = static_cast<MeasurementRegionMode>(region);
  const auto mode = surfaceSelectionControls_.regionMode;
  if (mode == MeasurementRegionMode::Click) {
    if (active)
      ImGui::TextDisabled("Click a visible mesh face");
    int pickMode = static_cast<int>(surfaceSelectionControls_.mode);
    if (ImGui::Combo("Pick mode", &pickMode, "Triangle\0Connected patch\0Connected shell\0"))
      surfaceSelectionControls_.mode = static_cast<MeasurementSurfacePickMode>(pickMode);
    int filter = static_cast<int>(surfaceSelectionControls_.filter);
    if (ImGui::Combo("Shell filter", &filter, "All\0Open only\0Closed only\0"))
      surfaceSelectionControls_.filter = static_cast<MeasurementSurfaceFilter>(filter);
    ShowItemTooltip("Filter by the complete source shell containing the picked face.");
  } else {
    int target = static_cast<int>(surfaceSelectionControls_.regionTarget);
    if (ImGui::Combo("Target", &target, "Faces\0Whole occurrences\0"))
      surfaceSelectionControls_.regionTarget = static_cast<MeasurementRegionTarget>(target);
    if (mode == MeasurementRegionMode::Box) {
      int boxRule = static_cast<int>(surfaceSelectionControls_.boxRule);
      if (ImGui::Combo("Box inclusion", &boxRule, "Intersects\0Fully contained\0"))
        surfaceSelectionControls_.boxRule = static_cast<MeasurementRegionBoxRule>(boxRule);
      ShowItemTooltip("Intersects includes contact. Fully contained requires the entire face or occurrence to fit in the box.");
    } else {
      int visibility = static_cast<int>(surfaceSelectionControls_.regionVisibility);
      if (ImGui::Combo("Visibility", &visibility, "Visible only\0Through\0"))
        surfaceSelectionControls_.regionVisibility = static_cast<MeasurementRegionVisibility>(visibility);
      ShowItemTooltip("Visible only takes the front source face at each covered pixel. Through also includes hidden overlaps.");
      if (active) {
        ImGui::TextDisabled("Drag in the viewport to select");
        if (mode == MeasurementRegionMode::Lasso)
          ShowItemTooltip("The lasso closes between its ends and fills crossings by the even-odd rule.");
      }
    }
  }
  int operation = static_cast<int>(surfaceSelectionControls_.operation);
  if (ImGui::Combo("Operation", &operation, "Replace\0Add\0Remove\0"))
    surfaceSelectionControls_.operation = static_cast<SurfaceSelectionOperation>(operation);
  constexpr double minCrease = 0.0, maxCrease = 180.0;
  ImGui::SliderScalar("Crease angle", ImGuiDataType_Double, &surfaceSelectionControls_.creaseDegrees,
                      &minCrease, &maxCrease, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
  ShowItemTooltip("Maximum angle between adjacent faces for Connected patch and Grow.");

  if (mode == MeasurementRegionMode::Box) {
    ImGui::SeparatorText("Selection box");
    const auto editVector = [](const char *label, const char *id, glm::dvec3 &value) {
      ImGui::TextUnformatted(label);
      ImGui::SetNextItemWidth(-FLT_MIN);
      return ImGui::InputScalarN(id, ImGuiDataType_Double, glm::value_ptr(value),
                                3, nullptr, nullptr, "%.9g");
    };
    auto box = surfaceSelectionControls_.regionBox;
    bool changed = editVector("Center X / Y / Z (renderer units)", "##RegionCenter", box.center);
    changed |= editVector("Rotation X / Y / Z (degrees)", "##RegionRotation", box.rotationDegrees);
    ShowItemTooltip("The Euler rotation matrix is Rz * Ry * Rx.");
    changed |= editVector("Dimensions X / Y / Z (renderer units)", "##RegionDimensions", box.dimensions);
    ShowItemTooltip("Enter positive full lengths along the local box axes.");
    if (changed)
      setMeasurementRegionBox(box);
    const auto scale = renderer::ResolveMeasurementScale({}, measurementSceneScale_, declaredMeasurementScale_);
    const auto dimensions = surfaceSelectionControls_.regionBox.dimensions;
    const double volume = dimensions.x * dimensions.y * dimensions.z;
    ImGui::TextWrapped("Selection box volume  %s", MeasurementVolumeLabel(volume, measurementDisplayUnit_, scale).c_str());
    if (ImGui::TreeNode("Box-local bounds")) {
      ImGui::TextWrapped("Ranges in renderer units from the box center, along the rotated axes.");
      constexpr std::array axes{'X', 'Y', 'Z'};
      for (int axis = 0; axis < static_cast<int>(axes.size()); ++axis) {
        const double half = dimensions[axis] * 0.5;
        ImGui::TextWrapped("%c  %.9g to %.9g", axes[axis], -half, half);
      }
      ImGui::TreePop();
    }
    if (active)
      ImGui::TextWrapped("Drag the center to move, squares to resize, or diamonds to rotate.");
    if (ImGui::Button("Select from box"))
      surfaceSelectionAction_ = SurfaceSelectionAction::ApplyBox;
    ShowItemTooltip("Select whole faces or occurrences using Box inclusion.");
    if (ImGui::Button("Fit box to model"))
      surfaceSelectionAction_ = SurfaceSelectionAction::FitBox;
  }

  const auto &summary = surfaceSelectionSummary_;
  if (ImGui::BeginTable("##SurfaceActions", 2, actionsFlags)) {
    const auto drawAction = [&](const char *label, SurfaceSelectionAction action, bool disabled,
                                const char *help) {
      ImGui::TableNextColumn();
      ImGui::BeginDisabled(disabled);
      if (ImGui::Button(label, {-FLT_MIN, 0.0f}))
        surfaceSelectionAction_ = action;
      ImGui::EndDisabled();
      ShowItemTooltip(help, ImGuiHoveredFlags_AllowWhenDisabled);
    };
    drawAction("Grow", SurfaceSelectionAction::Grow, summary.faces == 0,
               "Add one neighboring ring within the crease angle.");
    drawAction("Shrink", SurfaceSelectionAction::Shrink, summary.faces == 0,
               "Remove one boundary ring. A closed selection has no boundary ring.");
    drawAction("Clear", SurfaceSelectionAction::Clear, summary.occurrences == 0,
               "Clear the selection. Undo restores it.");
    drawAction("Undo", SurfaceSelectionAction::Undo, !summary.canUndo,
               "Restore the previous selection (Backspace in the viewport).");
    ImGui::EndTable();
  }

  const bool hasSurfaceQuantities = summary.faces != 0 || !summary.solids.empty();
  if (mode == MeasurementRegionMode::Box || hasSurfaceQuantities) {
    drawMeasurementDisplayUnits();
    const bool hasBoxResult = mode == MeasurementRegionMode::Box && measurementBoxSummary_.has_value();
    if (hasSurfaceQuantities || hasBoxResult) {
      const auto scale = ApplyMeasurementScaleDeclaration(
          hasBoxResult ? measurementBoxSummary_->measurementScale : summary.measurementScale,
          declaredMeasurementScale_);
      DrawMeasurementScaleDeclaration(scale, declaredMeasurementScale_, measurementScaleInput_);
    }
  }
  if (mode == MeasurementRegionMode::Box)
    drawMeasurementBoxResult();

  ImGui::SeparatorText("Selected surface");
  ImGui::TextWrapped("Faces  %zu  |  Occurrences  %zu", summary.faces, summary.occurrences);
  ImGui::TextWrapped("Connected components  %zu", summary.connectedComponents);
  ImGui::TextWrapped("Open %zu  |  Closed %zu  |  Non-manifold %zu", summary.openComponents,
                     summary.closedComponents, summary.nonManifoldComponents);
  ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSurfaceBoundaryColor), "Boundary loops  %zu", summary.boundaryLoops);
  ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSurfaceBoundaryColor), "Boundary edges  %zu", summary.boundaryEdges);
  ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kSurfaceNonManifoldColor), "Non-manifold edges  %zu", summary.nonManifoldEdges);
  drawMeasurementCircleBoundaries();

  ImGui::SeparatorText("Source shells");
  ImGui::TextWrapped("Open %zu  |  Closed %zu  |  Non-manifold %zu", summary.openSourceComponents,
                     summary.closedSourceComponents, summary.nonManifoldSourceComponents);
  if (hasSurfaceQuantities) {
    const auto scale = ApplyMeasurementScaleDeclaration(summary.measurementScale, declaredMeasurementScale_);
    if (summary.faces != 0)
      drawSurfaceAreaValues(scale);
    if (!summary.solids.empty())
      drawSurfaceVolumeValues(scale);
  }
  if (ImGui::CollapsingHeader("Surface selection rules")) {
    ImGui::TextWrapped("Connected patch follows shared edges within the crease angle. Connected shell follows the full source component.");
    ImGui::TextWrapped("Rectangle and lasso include faces crossing the region. A lasso is closed automatically and uses even-odd fill.");
    ImGui::TextWrapped("Exact seam copies can connect within the same source shell. Separate touching pieces and instances keep their identities.");
    ImGui::TextWrapped("Gold edges outline the selected surface. Red edges mark non-manifold junctions. "
                       "Magenta edges show other solid-volume defects where a location is available.");
    ImGui::TextWrapped("The highlight shows all selected faces, including faces behind other geometry.");
    ImGui::TextWrapped("Volume uses complete selected shells. Within an occurrence, nested shells alternate "
                       "between material and cavities. Whole-occurrence selection includes the inner shells.");
    ImGui::TextWrapped("Volume uses consistent outward winding for orientable shells, including mirrored instances.");
  }
}

void GuiManager::drawSurfaceAreaValues(const renderer::MeasurementScale &scale) {
  const auto &summary = surfaceSelectionSummary_;
  ImGui::SeparatorText("Area and boundaries");
  ImGui::TextWrapped("True surface area  %s",
                     MeasurementAreaLabel(summary.surfaceAreaWorld, measurementDisplayUnit_, scale).c_str());
  int plane = static_cast<int>(surfaceProjection_);
  if (ImGui::Combo("Projection plane", &plane, "None\0XY\0XZ (ground)\0YZ\0"))
    surfaceProjection_ = static_cast<MeasurementAreaPlane>(plane);
  if (surfaceProjection_ != MeasurementAreaPlane::AsDrawn) {
    const auto index = static_cast<size_t>(surfaceProjection_) - 1;
    constexpr std::array planes{"XY", "XZ (ground)", "YZ"};
    ImGui::TextWrapped("Projected area on %s  %s", planes[index],
                       MeasurementAreaLabel(summary.projectedAreasWorld[index], measurementDisplayUnit_, scale).c_str());
    ImGui::TextWrapped("Areas of projected faces are summed. Overlaps count separately.");
  }
  const auto area = surfaceProjection_ == MeasurementAreaPlane::AsDrawn ? summary.surfaceAreaWorld
      : summary.projectedAreasWorld[static_cast<size_t>(surfaceProjection_) - 1];
  ImGui::BeginDisabled(!std::isfinite(area));
  drawSurfaceAnnotationButton(util::ReviewMeasurementKind::SurfaceArea,
      surfaceProjection_ == MeasurementAreaPlane::AsDrawn ? "Annotate surface area" : "Annotate projected area");
  ImGui::EndDisabled();
  if (!summary.boundaryLoopLengthsWorld.empty() &&
      ImGui::TreeNodeEx("Boundary loop lengths", ImGuiTreeNodeFlags_DefaultOpen)) {
    const double factor = scale.metersPerRendererUnit.value_or(1.0);
    for (size_t index = 0; index < summary.boundaryLoopLengthsWorld.size(); ++index) {
      ImGui::TextWrapped("Loop %zu  %s", index + 1,
                         MeasurementLengthLabel(summary.boundaryLoopLengthsWorld[index] * factor,
                                                measurementDisplayUnit_, scale.metersPerRendererUnit.has_value()).c_str());
    }
    ImGui::TreePop();
  }
}

void GuiManager::drawSurfaceVolumeValues(const renderer::MeasurementScale &scale) {
  ImGui::SeparatorText("Enclosed material volume");
  const size_t matchedSeams = surfaceSelectionSummary_.volumeMatchedSeams;
  if (matchedSeams > 0)
    ImGui::TextWrapped("Volume matched %zu exact source %s.", matchedSeams, matchedSeams == 1 ? "seam" : "seams");
  drawMeasurementSolidValues(surfaceSelectionSummary_.solids, scale);
  const auto& solids = surfaceSelectionSummary_.solids;
  ImGui::BeginDisabled(!std::ranges::all_of(solids, [](const auto& solid) {
    return solid.materialVolumeWorld && std::isfinite(*solid.materialVolumeWorld);
  }));
  drawSurfaceAnnotationButton(util::ReviewMeasurementKind::SolidVolume, "Annotate material volume");
  ImGui::EndDisabled();
}

void GuiManager::drawMeasurementSolidValues(std::span<const SurfaceSolidVolumeSummary> solids,
                                            const renderer::MeasurementScale &scale, bool insideBox) {
  const auto validVolume = [](const SurfaceSolidVolumeSummary &solid) {
    return solid.materialVolumeWorld && std::isfinite(*solid.materialVolumeWorld) &&
           *solid.materialVolumeWorld >= 0.0;
  };
  size_t validCount = 0;
  double total = 0.0;
  for (const auto &solid : solids) {
    if (validVolume(solid)) {
      total += *solid.materialVolumeWorld;
      ++validCount;
    }
  }
  if (validCount > 1) {
    ImGui::TextWrapped("Sum of %zu solids  %s", validCount,
                       MeasurementVolumeLabel(total, measurementDisplayUnit_, scale).c_str());
    ImGui::TextWrapped("Overlapping solids count separately.");
  }

  for (const auto &solid : solids) {
    const char *label = solid.label.empty() ? "Solid selection" : solid.label.c_str();
    if (validVolume(solid)) {
      ImGui::TextWrapped("%s  |  %s", label,
                         MeasurementVolumeLabel(*solid.materialVolumeWorld, measurementDisplayUnit_, scale).c_str());
      if (solid.cavityCount > 0)
        ImGui::TextWrapped("%zu %s%s", solid.cavityCount, insideBox ? "source " : "",
                           solid.cavityCount == 1 ? "cavity" : "cavities");
    } else {
      ImGui::TextWrapped("%s  |  Unavailable", label);
      const char *reason = solid.diagnostic.empty() ? "Volume is unavailable for this selection." : solid.diagnostic.c_str();
      ImGui::TextWrapped("%s", reason);
    }
  }
}

void GuiManager::drawMeasurementBoxResult() {
  ImGui::SeparatorText("Clipped quantities");
  const bool hasFaces = surfaceSelectionSummary_.faces > 0;
  ImGui::BeginDisabled(!hasFaces);
  if (ImGui::Button("Measure inside box"))
    surfaceSelectionAction_ = SurfaceSelectionAction::MeasureBox;
  ImGui::EndDisabled();
  ShowItemTooltip("Measure the portions of the selected geometry inside the oriented box.",
                  ImGuiHoveredFlags_AllowWhenDisabled);
  if (!hasFaces)
    ImGui::TextWrapped("Select source faces or occurrences to measure inside the box.");
  if (!measurementBoxSummary_) {
    if (measurementBoxResultStale_)
      ImGui::TextWrapped("Box or source selection changed. Measure inside the box again.");
    return;
  }

  const auto &result = *measurementBoxSummary_;
  if (result.state == MeasurementBoxResultState::Invalid)
    ImGui::TextWrapped("Box measurement unavailable.");
  else if (result.state == MeasurementBoxResultState::Empty)
    ImGui::TextWrapped("No measurable surface area or material volume inside this box.");
  if (!result.diagnostic.empty())
    ImGui::TextWrapped("%s", result.diagnostic.c_str());
  if (result.state == MeasurementBoxResultState::Invalid)
    return;

  const auto scale = ApplyMeasurementScaleDeclaration(result.measurementScale, declaredMeasurementScale_);
  ImGui::TextWrapped("Surface area inside box  %s",
                     MeasurementAreaLabel(result.clippedSurfaceAreaWorld, measurementDisplayUnit_, scale).c_str());
  ImGui::BeginDisabled(!std::isfinite(result.clippedSurfaceAreaWorld));
  drawSurfaceAnnotationButton(util::ReviewMeasurementKind::RegionArea, "Annotate area inside box");
  ImGui::EndDisabled();
  ImGui::TextWrapped("Clipped source faces  %zu", result.clippedFaceCount);
  if (result.boundaryToleranceWorld > 0.0 && std::isfinite(result.boundaryToleranceWorld)) {
    const auto units = renderer::GetMeasurementDisplayUnits(measurementDisplayUnit_, scale.metersPerRendererUnit.has_value());
    const auto tolerance = MeasurementMagnitudeLabel(
        result.boundaryToleranceWorld * scale.metersPerRendererUnit.value_or(1.0), units);
    ImGui::TextWrapped("Maximum boundary tolerance  %s", tolerance.c_str());
  }
  ImGui::TextWrapped("Surface area uses the selected source faces. Material volume uses the intersection of validated solids with the box.");
  if (result.state == MeasurementBoxResultState::Ready)
    ImGui::TextWrapped("Cyan shows clipped source faces. Violet shows the solid intersection boundary.");
  if (result.previewTruncated)
    ImGui::TextWrapped("Viewport preview shows a subset of the intersection.");
  if (!result.solids.empty()) {
    ImGui::SeparatorText("Material volume inside box");
    drawMeasurementSolidValues(result.solids, scale, true);
    ImGui::BeginDisabled(!std::ranges::all_of(result.solids, [](const auto& solid) {
      return solid.materialVolumeWorld && std::isfinite(*solid.materialVolumeWorld);
    }));
    drawSurfaceAnnotationButton(util::ReviewMeasurementKind::RegionVolume, "Annotate volume inside box");
    ImGui::EndDisabled();
  }
}

void GuiManager::drawPlanarAreaControls(bool active) {
  using renderer::PlanarAreaError;
  const bool editing = measurementEditingIndex_.has_value();
  if (editing) {
    ImGui::TextWrapped("Editing %s", savedMeasurements_[*measurementEditingIndex_].record.name.c_str());
    if (ImGui::SmallButton("Cancel outline edit")) {
      clearMeasurementDraft();
      return;
    }
    if (measurementEditObservationChanged_)
      ImGui::TextWrapped("The source changed during this edit. Cancel and reopen the annotation to edit its current outline.");
  }
  drawMeasurementDisplayUnits();
  drawMeasurementSnapControls(MeasurementMode::PlanarArea);
  int plane = static_cast<int>(planarOutline_.plane);
  if (ImGui::Combo("Measurement plane", &plane, "As drawn\0XY\0XZ (ground)\0YZ\0")) {
    rememberPlanarAreaEdit();
    planarOutline_.plane = static_cast<MeasurementAreaPlane>(plane);
  }
  ShowItemTooltip("Axis projections use a plane through the first outer vertex. Renderer +Y is up.");

  ImGui::SeparatorText("Outline");
  ImGui::BeginDisabled(planarMovingVertex_.has_value());
  if (ImGui::BeginCombo("Loop", PlanarLoopLabel(planarOutline_.activeLoop).c_str())) {
    for (size_t index = 0; index < planarOutline_.loops.size(); ++index) {
      if (ImGui::Selectable(PlanarLoopLabel(index).c_str(), index == planarOutline_.activeLoop)) {
        planarOutline_.activeLoop = index;
        resetPlanarVertexSelection();
      }
    }
    ImGui::EndCombo();
  }
  ImGui::EndDisabled();

  const size_t loopIndex = planarOutline_.activeLoop;
  const bool closed = planarOutline_.loops[loopIndex].closed;
  const size_t vertexCount = planarOutline_.loops[loopIndex].vertices.size();
  ImGui::TextDisabled("%zu vertices  |  %s", vertexCount, closed ? "Closed" : "Open");
  if (active && planarMovingVertex_)
    ImGui::TextWrapped("Pick a replacement for vertex %zu.", *planarMovingVertex_ + 1);
  else if (active && !closed)
    ImGui::TextWrapped("Pick vertices in order, then close the loop.");
  if (active && canPlaceMeasurementPoint() && measurementCandidate_) {
    ImGui::TextWrapped("%s  |  %s", MeasurementSnapLabel(measurementCandidate_->kind),
                       measurementCandidate_->occurrenceLabel.c_str());
  }

  if (ImGui::BeginTable("PlanarLoopActions", 2, ImGuiTableFlags_SizingStretchSame)) {
    const auto action = [](const char *label, bool enabled) {
      ImGui::TableNextColumn();
      ImGui::BeginDisabled(!enabled);
      const bool pressed = ImGui::Button(label, {-FLT_MIN, 0.0f});
      ImGui::EndDisabled();
      return pressed;
    };
    if (closed) {
      if (action("Reopen loop", !planarMovingVertex_)) {
        rememberPlanarAreaEdit();
        planarOutline_.loops[loopIndex].closed = false;
      }
    } else {
      if (action("Close loop", vertexCount >= 3 && !planarMovingVertex_))
        closePlanarAreaLoop();
      ShowItemTooltip("Connect the final vertex to the first (Enter).", ImGuiHoveredFlags_AllowWhenDisabled);
    }
    const bool allClosed = std::ranges::all_of(planarOutline_.loops, [](const auto &loop) { return loop.closed; });
    if (action("Add hole", allClosed && !planarMovingVertex_)) {
      rememberPlanarAreaEdit();
      planarOutline_.loops.emplace_back();
      planarOutline_.activeLoop = planarOutline_.loops.size() - 1;
      resetPlanarVertexSelection();
      measurementToolChange_ = ViewportTool::Measure;
    }
    if (action("Undo outline edit", !planarHistory_.empty() && !planarMovingVertex_))
      undoMeasurementPoint();
    ShowItemTooltip("Undo the last outline change (Backspace).", ImGuiHoveredFlags_AllowWhenDisabled);
    if (action("Remove hole", planarOutline_.activeLoop != 0 && !planarMovingVertex_)) {
      rememberPlanarAreaEdit();
      planarOutline_.loops.erase(planarOutline_.loops.begin() + planarOutline_.activeLoop);
      planarOutline_.activeLoop = 0;
      resetPlanarVertexSelection();
    }
    const bool hasOutline = planarOutline_.loops.size() > 1 || !planarOutline_.loops.front().vertices.empty();
    if (action("Clear outline", hasOutline && !planarMovingVertex_)) {
      rememberPlanarAreaEdit();
      planarOutline_.loops.clear();
      planarOutline_.loops.emplace_back();
      planarOutline_.activeLoop = 0;
      resetPlanarVertexSelection();
    }
    ImGui::EndTable();
  }

  auto &loop = planarOutline_.loops[planarOutline_.activeLoop];
  const auto vertexLabel = [](size_t index) { return "Vertex " + std::to_string(index + 1); };
  if (!loop.vertices.empty()) {
    const auto preview = planarSelectedVertex_ ? vertexLabel(*planarSelectedVertex_) : "Choose a vertex";
    ImGui::BeginDisabled(planarMovingVertex_.has_value());
    if (ImGui::BeginCombo("Edit vertex", preview.c_str())) {
      for (size_t index = 0; index < loop.vertices.size(); ++index) {
        const auto label = vertexLabel(index) + (MeasurementNeedsRebind(loop.vertices[index].status) ? " (re-anchor)" : "");
        if (ImGui::Selectable(label.c_str(), planarSelectedVertex_ == index)) {
          planarSelectedVertex_ = index;
          planarNumericEdit_ = loop.vertices[index].point.worldPosition;
        }
      }
      ImGui::EndCombo();
    }
    ImGui::EndDisabled();
  }
  if (planarSelectedVertex_) {
    const size_t index = *planarSelectedVertex_;
    const auto &anchor = loop.vertices[index];
    if (anchor.fromGeometry)
      ImGui::TextWrapped("%s  |  %s", MeasurementSnapLabel(anchor.point.kind), anchor.point.occurrenceLabel.c_str());
    if (MeasurementNeedsRebind(anchor.status)) {
      const auto status = util::ReviewMeasurementStatusLabel(anchor.status);
      ImGui::TextWrapped("%.*s. Pick a replacement or enter fixed coordinates.",
                         static_cast<int>(status.size()), status.data());
    }
    if (planarMovingVertex_) {
      if (ImGui::SmallButton("Cancel move")) {
        planarMovingVertex_.reset();
        measurementCandidate_.reset();
      }
    } else {
      if (ImGui::SmallButton("Pick replacement")) {
        planarMovingVertex_ = index;
        measurementToolChange_ = ViewportTool::Measure;
      }
      DrawMeasurementCoordinates("##EditPlanarVertex", planarNumericEdit_);
      ImGui::BeginDisabled(anchor.point.worldPosition == planarNumericEdit_ ||
                           !FiniteMeasurementPosition(planarNumericEdit_));
      if (ImGui::SmallButton("Use coordinates")) {
        setPlanarAreaVertex({{.worldPosition = planarNumericEdit_, .occurrenceLabel = "Entered coordinates"}, false}, index);
      }
      ImGui::EndDisabled();
      if (ImGui::SmallButton("Remove vertex")) {
        rememberPlanarAreaEdit();
        loop.vertices.erase(loop.vertices.begin() + index);
        if (loop.vertices.size() < 3)
          loop.closed = false;
        resetPlanarVertexSelection();
      }
    }
  }
  if (!planarMovingVertex_ && !loop.closed && ImGui::CollapsingHeader("Numeric coordinates")) {
    DrawMeasurementCoordinates("##AppendPlanarVertex", planarNumericAppend_);
    ImGui::BeginDisabled(!FiniteMeasurementPosition(planarNumericAppend_));
    if (ImGui::SmallButton("Add vertex")) {
      setPlanarAreaVertex({{.worldPosition = planarNumericAppend_, .occurrenceLabel = "Entered coordinates"}, false});
    }
    ImGui::EndDisabled();
  }

  if (planarAreaNeedsRebind()) {
    ImGui::TextWrapped("Re-anchor the affected vertices before updating the saved area.");
    return;
  }
  if (measurementEditObservationChanged_)
    return;
  const auto *result = planarAreaResult();
  if (!result)
    return;
  ImGui::SeparatorText("Results");
  if (result->error != PlanarAreaError::None) {
    if (result->offendingLoop < planarOutline_.loops.size()) {
      const auto label = PlanarLoopLabel(result->offendingLoop);
      if (result->offendingVertex < planarOutline_.loops[result->offendingLoop].vertices.size())
        ImGui::TextUnformatted((label + " / " + vertexLabel(result->offendingVertex)).c_str());
      else
        ImGui::TextUnformatted(label.c_str());
    }
    ImGui::TextWrapped("%s", PlanarAreaDiagnostic(result->error));
  } else {
    auto scale = planarAreaScale();
    auto &declaredScale = editing ? measurementEditDeclaredScale_ : declaredMeasurementScale_;
    auto &scaleInput = editing ? measurementEditScaleInput_ : measurementScaleInput_;
    if (DrawMeasurementScaleDeclaration(scale, declaredScale, scaleInput))
      scale = planarAreaScale();
    const auto unit = editing ? measurementEditDisplayUnit_ : measurementDisplayUnit_;
    ImGui::TextWrapped("Planar area  %s", MeasurementAreaLabel(result->area, unit, scale).c_str());
    const auto length = [&](double worldLength) {
      return MeasurementLengthLabel(worldLength * scale.metersPerRendererUnit.value_or(1.0),
                                    unit, scale.metersPerRendererUnit.has_value());
    };
    ImGui::TextWrapped("Total boundary length  %s", length(result->perimeter).c_str());
    if (result->loopLengths.size() > 1 && ImGui::TreeNodeEx("Loop lengths", ImGuiTreeNodeFlags_DefaultOpen)) {
      for (size_t index = 0; index < result->loopLengths.size(); ++index)
        ImGui::TextWrapped("%s  %s", PlanarLoopLabel(index).c_str(), length(result->loopLengths[index]).c_str());
      ImGui::TreePop();
    }
  }
  if (ImGui::TreeNode("Outline tolerances")) {
    if (planarOutline_.plane == MeasurementAreaPlane::AsDrawn)
      ImGui::TextWrapped("Coplanarity  %.6g renderer units", result->coplanarityTolerance);
    ImGui::TextWrapped("Closure and contact  %.6g renderer units", result->closureTolerance);
    ImGui::TreePop();
  }
  ImGui::BeginDisabled(result->error != PlanarAreaError::None || planarMovingVertex_.has_value());
  if (ImGui::Button(editing ? "Apply outline changes" : "Save area annotation"))
    savePlanarAreaAnnotation();
  ImGui::EndDisabled();
}

void GuiManager::focusMeasurementItem(MeasurementFocus target) {
  if (measurementFocus_ == target) {
    measurementFocus_ = MeasurementFocus::None;
    ImGui::SetKeyboardFocusHere();
    ImGui::SetNavCursorVisible(true);
  }
}

void GuiManager::drawMeasurementAnchors() {
  const auto mode = measurementDraftMode();
  const bool geometryOnly = mode == MeasurementMode::EdgeAngle || mode == MeasurementMode::FaceAngle ||
                            mode == MeasurementMode::Circle;
  if (!measurementPoints_.empty()) {
    ImGui::SeparatorText("Anchors");
    for (size_t index = 0; index < measurementPoints_.size(); ++index) {
      const auto &anchor = measurementPoints_[index];
      std::string label = measurementAnchorLabel(mode, index);
      label += "  |  " + anchor.point.occurrenceLabel + "###MeasurementAnchor";
      ImGui::PushID(static_cast<int>(index));
      ImGui::BeginDisabled(measurementMovingAnchor_.has_value());
      if (ImGui::Selectable(label.c_str(), measurementSelectedAnchor_ == index)) {
        if (measurementSelectedAnchor_ == index) {
          measurementSelectedAnchor_.reset();
        } else {
          measurementSelectedAnchor_ = index;
          measurementNumericEdit_ = anchor.point.worldPosition;
          if (!geometryOnly && MeasurementItemActivatedByNavigation())
            measurementFocus_ = MeasurementFocus::EditCoordinates;
        }
      }
      ImGui::EndDisabled();
      ImGui::PopID();
    }
    if (measurementSelectedAnchor_) {
      const auto &anchor = measurementPoints_[*measurementSelectedAnchor_];
      if (anchor.fromGeometry) {
        ImGui::TextWrapped("%s  |  %s", MeasurementSnapLabel(anchor.point.kind),
                           anchor.point.occurrenceLabel.c_str());
        if (const auto &project = anchor.point.projectCoordinates) {
          ImGui::TextDisabled("IFC project coordinates");
          ImGui::TextWrapped("%.12g, %.12g, %.12g", project->x, project->y, project->z);
        }
      }
      if (MeasurementNeedsRebind(anchor.status)) {
        const auto status = util::ReviewMeasurementStatusLabel(anchor.status);
        ImGui::TextWrapped("%.*s. %s", static_cast<int>(status.size()), status.data(),
                           geometryOnly ? "Pick a replacement." : "Pick a replacement or enter fixed coordinates.");
      }
      if (measurementMovingAnchor_) {
        if (ImGui::SmallButton("Cancel move"))
          measurementMovingAnchor_.reset();
      } else if (ImGui::SmallButton("Pick replacement")) {
        measurementMovingAnchor_ = measurementSelectedAnchor_;
        measurementToolChange_ = ViewportTool::Measure;
      }
      if (!geometryOnly) {
        focusMeasurementItem(MeasurementFocus::EditCoordinates);
        DrawMeasurementCoordinates("##EditMeasurementAnchor", measurementNumericEdit_);
        const bool changed = anchor.point.worldPosition != measurementNumericEdit_;
        const bool valid = FiniteMeasurementPosition(measurementNumericEdit_);
        ImGui::BeginDisabled(!changed || !valid);
        if (ImGui::SmallButton("Use coordinates")) {
          const bool keyboard = MeasurementItemActivatedByNavigation();
          const MeasurementCandidate point{.worldPosition = measurementNumericEdit_,
                                           .occurrenceLabel = "Entered coordinates"};
          if (setMeasurementAnchor({point, false}, measurementSelectedAnchor_) && keyboard && canFinishMeasurement())
            measurementFocus_ = MeasurementFocus::Finish;
        }
        ImGui::EndDisabled();
        if (!valid)
          ImGui::TextWrapped("Enter finite coordinates within the supported range.");
        else if (!changed)
          ShowItemTooltip("Change a coordinate to apply it.", ImGuiHoveredFlags_AllowWhenDisabled);
      }
    }
  }
  if (!geometryOnly && !measurementMovingAnchor_ && canPlaceMeasurementPoint()) {
    if (measurementFocus_ == MeasurementFocus::AppendCoordinates)
      ImGui::SetNextItemOpen(true);
    if (ImGui::CollapsingHeader("Numeric coordinates", ImGuiTreeNodeFlags_DefaultOpen)) {
      ImGui::Text("Add %s", measurementAnchorLabel(mode, measurementPoints_.size()).c_str());
      focusMeasurementItem(MeasurementFocus::AppendCoordinates);
      DrawMeasurementCoordinates("##AppendMeasurementAnchor", measurementNumericAppend_);
      const bool valid = FiniteMeasurementPosition(measurementNumericAppend_);
      ImGui::BeginDisabled(!valid);
      if (ImGui::SmallButton("Add point")) {
        const bool keyboard = MeasurementItemActivatedByNavigation();
        const MeasurementCandidate point{.worldPosition = measurementNumericAppend_,
                                         .occurrenceLabel = "Entered coordinates"};
        if (setMeasurementAnchor({point, false}) && keyboard)
          measurementFocus_ = canPlaceMeasurementPoint() ? MeasurementFocus::AppendCoordinates
                                                          : MeasurementFocus::Finish;
      }
      ImGui::EndDisabled();
      if (!valid)
        ImGui::TextWrapped("Enter finite coordinates within the supported range.");
    }
  }
}

void GuiManager::drawMeasurementDisplayUnits() {
  auto &preference = measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_;
  int displayUnit = static_cast<int>(preference);
  if (ImGui::Combo("Display units", &displayUnit, "Metres (m)\0Centimetres (cm)\0Millimetres (mm)\0"))
    preference = static_cast<renderer::MeasurementDisplayUnit>(displayUnit);
}

void GuiManager::beginMeasurementThicknessProbe(size_t index, bool replace) {
  if (index >= savedMeasurements_.size() || !measurementPoints_.empty() || measurementEditingIndex_ || hasPlanarAreaDraft())
    return;
  const auto &record = savedMeasurements_[index].record;
  if (!record.thickness)
    return;
  clearMeasurementDraft();
  cancelSurfaceAnnotationRebind();
  circleBoundaryRebindId_.reset();
  measurementMode_ = MeasurementMode::Thickness;
  measurementThicknessControls_ = {record.thickness->mode, MeasurementWorldPoint(record.thickness->direction)};
  if (replace) {
    measurementEditingIndex_ = index;
    const auto scale = AnnotationScale(record);
    measurementEditDeclaredScale_ = scale.status == MeasurementUnitStatus::Declared ? scale.metersPerRendererUnit
                                                                                 : declaredMeasurementScale_;
    measurementEditScaleInput_ = scale.metersPerRendererUnit.value_or(measurementScaleInput_);
    measurementEditDisplayUnit_ = RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_);
  } else {
    measurementDisplayUnit_ = RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_);
  }
  measurementToolChange_ = ViewportTool::Measure;
  ImGui::SetScrollY(0.0f);
}

void GuiManager::drawMeasurementThicknessControls(bool active, bool keyboardEntry, bool escape) {
  using DirectionMode = util::ReviewMeasurementThicknessMode;
  ImGui::TextWrapped("Measure the first contiguous material interval inside the picked solid.");
  drawMeasurementDisplayUnits();
  int directionMode = static_cast<int>(measurementThicknessControls_.directionMode);
  if (ImGui::Combo("Direction", &directionMode, "Inward geometric normal\0Explicit world direction\0")) {
    measurementThicknessControls_.directionMode = static_cast<DirectionMode>(directionMode);
    invalidateMeasurementThicknessPreview();
  }

  const auto &direction = measurementThicknessControls_.worldDirection;
  const bool explicitDirection = measurementThicknessControls_.directionMode == DirectionMode::ExplicitWorld;
  if (explicitDirection) {
    ImGui::TextDisabled("World direction X / Y / Z (+Y up)");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputScalarN("##ThicknessDirection", ImGuiDataType_Double,
                            glm::value_ptr(measurementThicknessControls_.worldDirection), 3, nullptr, nullptr, "%.9g"))
      invalidateMeasurementThicknessPreview();
  }
  const bool validDirection = !explicitDirection || (FiniteMeasurementPosition(direction) && direction != glm::dvec3(0.0));
  if (measurementEditingIndex_)
    ImGui::TextWrapped("Re-probing %s", savedMeasurements_[*measurementEditingIndex_].record.name.c_str());
  if (!validDirection) {
    ImGui::TextWrapped("Enter a finite, nonzero world direction before picking.");
  } else if (active) {
    ImGui::TextWrapped("Click the interior of a face on the solid to %s.", measurementThicknessPreview_ ? "probe again" : "start");
    if (measurementCandidate_) {
      ImGui::TextDisabled("Under cursor  %s", measurementCandidate_->occurrenceLabel.c_str());
      ShowItemTooltip(measurementCandidate_->occurrenceLabel);
    } else {
      ImGui::Dummy({0.0f, ImGui::GetTextLineHeight()});
    }
  }

  if (const auto &preview = measurementThicknessPreview_) {
    ImGui::SeparatorText("Probe result");
    if (!preview->occurrenceLabel.empty())
      ImGui::TextWrapped("Source  %s", preview->occurrenceLabel.c_str());
    if (preview->distanceWorld) {
      const auto unit = measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_;
      const auto units = renderer::GetMeasurementDisplayUnits(unit, preview->scale.metersPerRendererUnit.has_value());
      const auto value = MeasurementMagnitudeLabel(*preview->distanceWorld * preview->scale.metersPerRendererUnit.value_or(1.0), units);
      ImGui::TextWrapped("Directional local thickness  %s", value.c_str());
      if (!preview->annotation && preview->diagnostic.empty())
        ImGui::TextWrapped("The source could not be captured for a repeatable annotation.");
    }
    if (!preview->diagnostic.empty())
      ImGui::TextWrapped("%s", preview->diagnostic.c_str());
    DrawThicknessEndpoints(preview->entry, preview->exit, preview->direction);

    auto &declaredScale = measurementEditingIndex_ ? measurementEditDeclaredScale_ : declaredMeasurementScale_;
    auto &scaleInput = measurementEditingIndex_ ? measurementEditScaleInput_ : measurementScaleInput_;
    if (preview->distanceWorld && DrawMeasurementScaleDeclaration(preview->scale, declaredScale, scaleInput)) {
      invalidateMeasurementThicknessPreview();
      statusMessage_ = "Scale changed. Pick the entry surface again.";
    }
  }

  const bool canFinish = canFinishMeasurement();
  if (canFinish && keyboardEntry)
    measurementFocus_ = MeasurementFocus::Finish;
  ImGui::BeginDisabled(!canFinish);
  if (canFinish)
    focusMeasurementItem(MeasurementFocus::Finish);
  if (ImGui::Button("Finish")) {
    const bool keyboard = MeasurementItemActivatedByNavigation();
    if (finishMeasurement()) {
      if (active)
        measurementToolChange_ = ViewportTool::Select;
      if (keyboard)
        measurementFocus_ = MeasurementFocus::Annotation;
    }
  }
  ImGui::EndDisabled();
  ShowItemTooltip(canFinish ? "Save the entry and exit faces with this measurement."
                            : "A valid probe with source evidence is required to save.",
                  ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine();
  const bool canCancel = active || measurementThicknessPreview_ || measurementEditingIndex_;
  ImGui::BeginDisabled(!canCancel);
  if ((ImGui::Button("Cancel") || escape) && canCancel) {
    const bool returnToAnnotation = measurementEditingIndex_ && (escape || MeasurementItemActivatedByNavigation());
    cancelMeasurement();
    if (active)
      measurementToolChange_ = ViewportTool::Select;
    if (returnToAnnotation)
      measurementFocus_ = MeasurementFocus::Annotation;
  }
  ImGui::EndDisabled();
}

void GuiManager::drawMeasurementSnapControls(MeasurementMode mode) {
  const auto snap = measureSnapMode();
  if (mode == MeasurementMode::EdgeAngle || mode == MeasurementMode::FaceAngle) {
    ImGui::TextDisabled("Snap  %s", MeasurementSnapLabel(snap));
  } else if (ImGui::BeginCombo("Snap", MeasurementSnapLabel(snap))) {
    auto &snapMode = mode == MeasurementMode::Circle ? measurementCircleSnapMode_ : measureSnapMode_;
    for (const auto &[kind, label] : kMeasurementSnaps) {
      if (mode == MeasurementMode::Circle && !IsCircleRimSnap(kind))
        continue;
      if (ImGui::Selectable(label, snapMode == kind)) {
        snapMode = kind;
        measurementCandidate_.reset();
      }
    }
    ImGui::EndCombo();
  }
  const bool radiusUsed = snap == MeasurementSnapKind::Vertex || snap == MeasurementSnapKind::Edge ||
      snap == MeasurementSnapKind::EdgeMidpoint || snap == MeasurementSnapKind::BoundsCorner;
  ImGui::BeginDisabled(!radiusUsed);
  ImGui::SliderFloat("Snap radius (px)", &measureSnapRadiusPixels_, 1.0f, 64.0f,
                     "%.0f", ImGuiSliderFlags_AlwaysClamp);
  ImGui::EndDisabled();
  if (!radiusUsed)
    ShowItemTooltip("Choose a vertex, edge, midpoint or bounds corner snap to adjust the radius.",
                    ImGuiHoveredFlags_AllowWhenDisabled);
}

void GuiManager::drawMeasurementsWindow(const GuiPanelBounds &workArea,
                                        ViewportTool tool) {
  if (!initialized_ || !imguiFrameOpen_)
    return;
  const bool alignmentPick = componentAlignmentOwnsViewport();
  const bool active = !alignmentPick && tool == ViewportTool::Measure;
  if (active && !measureToolWasActive_) {
    measurementsVisible_ = true;
    measurementsFocusRequested_ = true;
  }
  if (!alignmentPick)
    measureToolWasActive_ = active;
  if (!measurementsVisible_) {
    measurementsKeyboardEntryRequested_ = false;
    measurementFocus_ = MeasurementFocus::None;
    if (active)
      measurementToolChange_ = ViewportTool::Select;
    return;
  }
  if (!alignmentPick && std::exchange(measurementsFocusRequested_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGui::SetNextWindowPos({workArea.position.x + 16.0f * dpi,
                           workArea.position.y + 16.0f * dpi}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({360.0f * dpi, 540.0f * dpi}, ImGuiCond_FirstUseEver);
  if (!ImGui::Begin("Measurements", &measurementsVisible_)) {
    ImGui::End();
    return;
  }
  if (explodedAssemblyUiState_.isExploded) {
    ImGui::TextWrapped("%s", kExplosionMeasurementNote);
    ImGui::TextWrapped("Saved annotations are read-only in this view.");
    drawMeasurementAnnotations(true);
    ImGui::End();
    return;
  }
  if (alignmentPick) {
    ImGui::TextWrapped("Align components is using the viewport picker.");
    ImGui::End();
    return;
  }

  const bool keyboardEntry = std::exchange(measurementsKeyboardEntryRequested_, false);
  const bool editingWidget = ImGui::IsAnyItemActive();
  const bool escape = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
      !editingWidget && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
      ImGui::IsKeyPressed(ImGuiKey_Escape, false);
  if (!active && ImGui::Button("Pick in viewport"))
    measurementToolChange_ = ViewportTool::Measure;
  int modeIndex = static_cast<int>(measurementDraftMode());
  ImGui::BeginDisabled(!measurementPoints_.empty() || measurementEditingIndex_.has_value());
  if (ImGui::Combo("Measurement type", &modeIndex,
                   "Two-point ruler\0Chained ruler\0Three-point angle\0Edge angle\0Face angle\0Surface selection\0Planar area\0Fitted circle\0Directional local thickness\0",
                   static_cast<int>(MeasurementMode::Thickness) + 1)) {
    measurementMode_ = static_cast<MeasurementMode>(modeIndex);
    if (measurementMode_ != MeasurementMode::SurfaceSelection) {
      cancelSurfaceAnnotationRebind();
      circleBoundaryRebindId_.reset();
    }
    measurementCandidate_.reset();
    planarMovingVertex_.reset();
    invalidateMeasurementThicknessPreview();
  }
  ImGui::EndDisabled();
  if (!measurementPoints_.empty() || measurementEditingIndex_)
    ShowItemTooltip("Finish or cancel the current draft before changing measurement type.",
                    ImGuiHoveredFlags_AllowWhenDisabled);
  const auto mode = measurementDraftMode();
  if (mode == MeasurementMode::SurfaceSelection || mode == MeasurementMode::PlanarArea || mode == MeasurementMode::Thickness) {
    if (mode == MeasurementMode::SurfaceSelection)
      drawSurfaceSelectionControls(active);
    else if (mode == MeasurementMode::PlanarArea)
      drawPlanarAreaControls(active);
    else
      drawMeasurementThicknessControls(active, keyboardEntry, escape);
    drawMeasurementAnnotations();
    ImGui::End();
    if (!measurementsVisible_ && active)
      measurementToolChange_ = ViewportTool::Select;
    return;
  }
  const bool angle = isAngleMeasurement(mode);
  const bool circle = mode == MeasurementMode::Circle;
  if (keyboardEntry && circle && canFinishMeasurement()) {
    measurementFocus_ = MeasurementFocus::Finish;
  } else if (keyboardEntry && !circle && mode != MeasurementMode::EdgeAngle && mode != MeasurementMode::FaceAngle) {
    if (measurementSelectedAnchor_ && !measurementMovingAnchor_)
      measurementFocus_ = MeasurementFocus::EditCoordinates;
    else if (canPlaceMeasurementPoint() && !measurementMovingAnchor_)
      measurementFocus_ = MeasurementFocus::AppendCoordinates;
    else if (canFinishMeasurement())
      measurementFocus_ = MeasurementFocus::Finish;
  }
  if (angle) {
    ImGui::TextWrapped("%s", measurementAngleDescription(mode));
    if (mode == MeasurementMode::FaceAngle)
      ImGui::TextWrapped("Pick one planar mesh facet on each surface. For a curved surface, the result describes the selected facet.");
  } else {
    drawMeasurementDisplayUnits();
  }
  if (circle)
    ImGui::TextWrapped("Pick three or more points spread around a tessellated rim.");
  drawMeasurementSnapControls(mode);

  if (measurementEditingIndex_)
    ImGui::TextWrapped("Editing %s", savedMeasurements_[*measurementEditingIndex_].record.name.c_str());
  if (measurementEditObservationChanged_)
    ImGui::TextWrapped("The source changed during this edit. Cancel and reopen the annotation to edit its current anchors.");
  if (active) {
    if (measurementMovingAnchor_) {
      ImGui::TextDisabled("Click to replace %s", measurementAnchorLabel(mode, *measurementMovingAnchor_).c_str());
    } else if (canPlaceMeasurementPoint()) {
      ImGui::TextDisabled("Click to pick %s", measurementAnchorLabel(mode, measurementPoints_.size()).c_str());
    } else {
      ImGui::TextDisabled("Review the picks, then Finish");
    }
    // Leave the preview row in place when the cursor moves onto this panel.
    if (canPlaceMeasurementPoint() && measurementCandidate_)
      ImGui::Text("%s  |  %s", MeasurementSnapLabel(measurementCandidate_->kind),
                  measurementCandidate_->occurrenceLabel.c_str());
    else
      ImGui::Dummy({0.0f, ImGui::GetTextLineHeight()});
  }

  const bool canFinish = canFinishMeasurement();
  ImGui::BeginDisabled(!canFinish);
  if (canFinish)
    focusMeasurementItem(MeasurementFocus::Finish);
  if (ImGui::Button("Finish")) {
    const bool keyboard = MeasurementItemActivatedByNavigation();
    if (finishMeasurement()) {
      if (active)
        measurementToolChange_ = ViewportTool::Select;
      if (keyboard)
        measurementFocus_ = MeasurementFocus::Annotation;
    }
  }
  ImGui::EndDisabled();
  ShowItemTooltip(canFinish ? "Save the measurement annotation." : circle ? "A valid circle fit is required to save."
      : "Complete the required points or replace unresolved anchors.",
                  ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::SameLine();
  const bool canCancel = active || !measurementPoints_.empty() || measurementEditingIndex_;
  ImGui::BeginDisabled(!canCancel);
  const bool cancel = ImGui::Button("Cancel");
  if (canCancel && (cancel || escape)) {
    if (measurementMovingAnchor_ && escape) {
      measurementMovingAnchor_.reset();
      if (!circle && mode != MeasurementMode::EdgeAngle && mode != MeasurementMode::FaceAngle)
        measurementFocus_ = MeasurementFocus::EditCoordinates;
    } else {
      const bool returnToAnnotation = measurementEditingIndex_.has_value();
      const bool keyboard = escape || MeasurementItemActivatedByNavigation();
      cancelMeasurement();
      if (active)
        measurementToolChange_ = ViewportTool::Select;
      if (keyboard) {
        if (returnToAnnotation)
          measurementFocus_ = MeasurementFocus::Annotation;
        else if (!circle && mode != MeasurementMode::EdgeAngle && mode != MeasurementMode::FaceAngle)
          measurementFocus_ = MeasurementFocus::AppendCoordinates;
      }
    }
  }
  ImGui::EndDisabled();
  const float contentRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float undoWidth = ImGui::CalcTextSize("Undo last point").x +
                          2.0f * ImGui::GetStyle().FramePadding.x;
  if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + undoWidth <= contentRight)
    ImGui::SameLine();
  ImGui::BeginDisabled(measurementPoints_.empty() || measurementMovingAnchor_.has_value());
  if (ImGui::Button("Undo last point"))
    undoMeasurementPoint();
  ImGui::EndDisabled();
  ShowItemTooltip("Remove the last anchor (Backspace).");

  if (circle)
    drawMeasurementResults();
  drawMeasurementAnchors();
  if (!circle)
    drawMeasurementResults();
  drawMeasurementAnnotations();
  ImGui::End();
  if (!measurementsVisible_ && active)
    measurementToolChange_ = ViewportTool::Select;
}

void GuiManager::drawMeasurementAnnotations(bool readOnly) {
  if (savedMeasurements_.empty() && measurementAnnotationUndo_.empty() && measurementAnnotationRedo_.empty())
    return;
  if (measurementFocus_ == MeasurementFocus::Annotation)
    ImGui::SetNextItemOpen(true);
  if (!ImGui::CollapsingHeader("Annotations", ImGuiTreeNodeFlags_DefaultOpen))
    return;

  const bool editing = measurementEditingIndex_.has_value();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  ImGui::BeginDisabled(readOnly || editing || measurementAnnotationUndo_.empty());
  if (ImGui::SmallButton("Undo annotation"))
    stepMeasurementAnnotationHistory(false);
  ImGui::EndDisabled();
  const float redoWidth = ImGui::CalcTextSize("Redo annotation").x + 2.0f * ImGui::GetStyle().FramePadding.x;
  if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + redoWidth <= right)
    ImGui::SameLine();
  ImGui::BeginDisabled(readOnly || editing || measurementAnnotationRedo_.empty());
  if (ImGui::SmallButton("Redo annotation"))
    stepMeasurementAnnotationHistory(true);
  ImGui::EndDisabled();

  ImGui::BeginDisabled(editing);
  for (size_t index = 0; index < savedMeasurements_.size(); ++index) {
    const auto &record = savedMeasurements_[index].record;
    std::string label = record.name + "  |  " + AnnotationValueLabel(record);
    if (record.status != ReviewMeasurementStatus::Verified) {
      label += "  |  ";
      label += util::ReviewMeasurementStatusLabel(record.status);
    }
    if (!record.visible)
      label += "  |  Hidden";
    ImGui::PushID(static_cast<int>(record.id));
    if (!editing && selectedMeasurement_ == index)
      focusMeasurementItem(MeasurementFocus::Annotation);
    if (ImGui::Selectable((label + "###SavedMeasurement").c_str(), selectedMeasurement_ == index))
      selectedMeasurement_ = index;
    ShowItemTooltip(label, ImGuiHoveredFlags_ForTooltip);
    ImGui::PopID();
  }
  ImGui::EndDisabled();

  if (selectedMeasurement_ && *selectedMeasurement_ < savedMeasurements_.size()) {
    const size_t index = *selectedMeasurement_;
    auto &record = savedMeasurements_[index].record;
    const bool needsRebind = MeasurementNeedsRebind(record.status);
    const bool editableOutline = record.kind == ReviewMeasurementKind::PlanarArea;
    const bool meshQuantity = IsMeshQuantity(record.kind);
    const bool boundaryCircle = IsBoundaryCircle(record);
    ImGui::PushID(static_cast<int>(record.id));
    ImGui::TextWrapped("%s", record.name.c_str());
    if (record.status != ReviewMeasurementStatus::Verified) {
      const auto reviewStatus = util::ReviewMeasurementStatusLabel(record.status);
      ImGui::TextWrapped("Review status: %.*s", static_cast<int>(reviewStatus.size()), reviewStatus.data());
    }
    if (record.thickness && record.anchors.size() == 2) {
      const auto unit = RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_);
      const auto value = MeasurementMagnitudeLabel(record.canonicalValue,
          renderer::GetMeasurementDisplayUnits(unit, record.canonicalUnit == ReviewMeasurementCanonicalUnit::Meters));
      ImGui::TextWrapped("%s  %s", needsRebind ? "Last verified value" : "Directional local thickness",
                         value.c_str());
      ImGui::TextWrapped("Source  %s", record.anchors.front().occurrenceLabel.c_str());
      ImGui::TextWrapped("Direction  %s", ThicknessDirectionLabel(record.thickness->mode));
      DrawThicknessEndpoints(MeasurementWorldPoint(record.anchors[0].worldPosition),
                             MeasurementWorldPoint(record.anchors[1].worldPosition),
                             MeasurementWorldPoint(record.thickness->direction));
      if (needsRebind)
        ImGui::TextWrapped("Re-probe a source face to update this annotation.");
    } else if (record.circle) {
      if (needsRebind) {
        ImGui::SeparatorText("Last verified fit");
        ImGui::TextWrapped("%s", boundaryCircle ? "Choose a replacement mesh boundary to update this annotation."
                                                : "Re-anchor the affected rim points to update this annotation.");
      }
      DrawCircleFitValues(StoredCircleFit(*record.circle), AnnotationScale(record),
                          RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_), boundaryCircle);
    } else if (needsRebind) {
      ImGui::TextWrapped("Last verified value  %s", AnnotationValueLabel(record).c_str());
      ImGui::TextWrapped("%s", meshQuantity ? "Select replacement source geometry to update this annotation."
                                             : "Re-anchor the affected points to update this annotation.");
    } else if (record.kind == ReviewMeasurementKind::TwoPoint || record.kind == ReviewMeasurementKind::Chained) {
      std::vector<glm::dvec3> positions;
      positions.reserve(record.anchors.size());
      for (const auto &anchor : record.anchors)
        positions.push_back(MeasurementWorldPoint(anchor.worldPosition));
      const auto scale = AnnotationScale(record);
      if (auto path = renderer::MeasureViewportRuler(positions, scale.metersPerRendererUnit.value_or(1.0))) {
        auto &value = record.kind == ReviewMeasurementKind::Chained ? path->total : path->endpointSpan;
        value.distance = record.canonicalValue;
        value.horizontalDistance = record.horizontalDistance.value_or(value.horizontalDistance);
        value.elevationDelta = record.elevationDelta.value_or(value.elevationDelta);
        DrawMeasurementPath(*path, record.kind == ReviewMeasurementKind::Chained,
                            RulerDisplayUnit(record.displayUnit).value_or(measurementDisplayUnit_),
                            record.canonicalUnit == ReviewMeasurementCanonicalUnit::Meters);
      }
    } else if (record.kind <= ReviewMeasurementKind::FaceAngle) {
      ImGui::TextWrapped("%s", measurementAngleDescription(static_cast<MeasurementMode>(record.kind)));
    }

    if (measurementAnnotationNameId_ != record.id) {
      measurementAnnotationNameId_ = record.id;
      measurementAnnotationNameInput_ = record.name;
    }
    ImGui::BeginDisabled(readOnly || editing);
    ImGui::InputText("Annotation name", &measurementAnnotationNameInput_);
    const bool validName = !measurementAnnotationNameInput_.empty() && measurementAnnotationNameInput_.size() <= 512 &&
        std::ranges::none_of(measurementAnnotationNameInput_, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
    ImGui::BeginDisabled(!validName || measurementAnnotationNameInput_ == record.name);
    if (ImGui::SmallButton("Apply name")) {
      rememberMeasurementAnnotationEdit();
      record.name = measurementAnnotationNameInput_;
    }
    ImGui::EndDisabled();
    if (!validName)
      ShowItemTooltip("Enter a name of up to 512 UTF-8 bytes without control characters.", ImGuiHoveredFlags_AllowWhenDisabled);
    bool visible = record.visible;
    if (ImGui::Checkbox("Show in viewport", &visible)) {
      rememberMeasurementAnnotationEdit();
      record.visible = visible;
    }
    const bool angle = record.canonicalUnit == ReviewMeasurementCanonicalUnit::Radians;
    int displayUnit = angle ? record.displayUnit == ReviewMeasurementDisplayUnit::Radians
        : static_cast<int>(RulerDisplayUnit(record.displayUnit).value_or(renderer::MeasurementDisplayUnit::Meters));
    if (ImGui::Combo("Annotation units", &displayUnit, angle ? "Degrees\0Radians\0" : "Metres\0Centimetres\0Millimetres\0")) {
      rememberMeasurementAnnotationEdit();
      record.displayUnit = angle ? (displayUnit == 0 ? ReviewMeasurementDisplayUnit::Degrees : ReviewMeasurementDisplayUnit::Radians)
                                 : static_cast<ReviewMeasurementDisplayUnit>(displayUnit);
    }
    if (ImGui::SmallButton("Check tolerance…"))
      openReviewInspectionSheet(record.id);
    ImGui::BeginDisabled(!measurementPoints_.empty() || ((meshQuantity || record.circle || record.thickness) && hasPlanarAreaDraft()));
    if (record.thickness) {
      if (ImGui::SmallButton("Repeat probe"))
        beginMeasurementThicknessProbe(index, false);
      ShowItemTooltip("Use this direction setting to measure another location.");
      if (ImGui::SmallButton("Re-probe saved measurement"))
        editSavedMeasurement(index);
      ShowItemTooltip("Pick a new entry face and use Finish to update this annotation.");
    } else if (boundaryCircle) {
      if (ImGui::SmallButton("Re-anchor circle boundary"))
        beginCircleBoundaryRebind(record);
    } else if (meshQuantity) {
      if (ImGui::SmallButton("Re-anchor selection"))
        beginSurfaceAnnotationRebind(record);
    } else {
      if (ImGui::SmallButton(editableOutline ? "Edit saved outline" : "Edit saved measurement")) {
        const bool keyboard = MeasurementItemActivatedByNavigation();
        editSavedMeasurement(index);
        if (keyboard && measurementEditingIndex_ && !editableOutline && !record.circle &&
            measurementDraftMode() != MeasurementMode::EdgeAngle && measurementDraftMode() != MeasurementMode::FaceAngle)
          measurementFocus_ = MeasurementFocus::EditCoordinates;
      }
      if (ImGui::SmallButton("Re-anchor")) {
        editSavedMeasurement(index);
        if (measurementEditingIndex_ && editableOutline) {
          planarMovingVertex_ = planarSelectedVertex_;
          measurementToolChange_ = ViewportTool::Measure;
        } else if (measurementEditingIndex_ && measurementSelectedAnchor_) {
          measurementMovingAnchor_ = measurementSelectedAnchor_;
          measurementToolChange_ = ViewportTool::Measure;
        }
      }
    }
    ImGui::EndDisabled();
    if (ImGui::SmallButton("Delete selected measurement")) {
      rememberMeasurementAnnotationEdit();
      savedMeasurements_.erase(savedMeasurements_.begin() + index);
      selectedMeasurement_.reset();
      measurementAnnotationNameId_.reset();
    }
    ImGui::EndDisabled();
    ImGui::PopID();
  }

  if (!savedMeasurements_.empty() && ImGui::TreeNode("Export annotations")) {
    ImGui::TextUnformatted("Measurement CSV file");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##MeasurementCsvPath", &measurementCsvPath_);
    ImGui::BeginDisabled(measurementCsvPath_.empty() || measurementCsvExportRequest_.has_value());
    if (ImGui::SmallButton("Export measurement CSV")) {
      try {
        auto path = container::util::pathFromUtf8(measurementCsvPath_);
        if (path.extension().empty()) path += ".csv";
        if (ToLowerAscii(container::util::pathToUtf8(path.extension())) == ".csv")
          measurementCsvExportRequest_ = container::util::pathToUtf8(path);
        else
          statusMessage_ = "Enter a .csv file path for the measurement table.";
      } catch (const std::exception &error) {
        statusMessage_ = error.what();
      }
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
}

void GuiManager::drawMeasurementResults() {
  const auto mode = measurementDraftMode();
  if (measurementEditObservationChanged_ || (measurementEditingIndex_ && std::ranges::any_of(measurementPoints_, [](const auto &anchor) {
        return MeasurementNeedsRebind(anchor.status);
      })))
    return;
  if (isAngleMeasurement(mode)) {
    if (measurementPoints_.size() >= measurementMinimumPointCount(mode)) {
      ImGui::SeparatorText("Results");
      if (const auto angle = measureDraftAngle()) {
        ImGui::TextUnformatted(angleValueLabel(angle->radians).c_str());
      } else if (mode == MeasurementMode::PointAngle) {
        ImGui::TextWrapped("A and C must each define a nonzero arm from vertex B. Replace a coincident pick.");
      } else {
        ImGui::TextWrapped("The angle requires two nondegenerate %s. Replace the invalid pick.",
                           mode == MeasurementMode::EdgeAngle ? "edges" : "planar facets");
      }
    }
    return;
  }

  auto scale = measurementDraftScale();
  auto &declaredScale = measurementEditingIndex_ ? measurementEditDeclaredScale_ : declaredMeasurementScale_;
  auto &scaleInput = measurementEditingIndex_ ? measurementEditScaleInput_ : measurementScaleInput_;
  if (DrawMeasurementScaleDeclaration(scale, declaredScale, scaleInput))
    scale = measurementDraftScale();

  if (mode == MeasurementMode::Circle) {
    ImGui::SeparatorText("Circle fit");
    DrawCircleFitValues(measureDraftCircle(), scale,
                        measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_, false);
    return;
  }

  if (measurementPoints_.size() >= 2) {
    ImGui::SeparatorText("Results");
    const auto path = measureDraftPath(scale.metersPerRendererUnit.value_or(1.0));
    if (path) {
      ImGui::PushID("DraftMeasurementResults");
      DrawMeasurementPath(*path, mode == MeasurementMode::Chained,
                          measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_,
                          scale.metersPerRendererUnit.has_value());
      ImGui::PopID();
    } else {
      ImGui::TextWrapped("Coordinates or scale exceed the supported range.");
    }
  }

}

namespace {
std::optional<ImVec2> DrawThicknessInterval(ImDrawList &draw, const ImGuiViewport &viewport,
    const glm::dmat4 &viewProjection, glm::dvec3 entry, const std::optional<glm::dvec3> &exit,
    ImU32 color, std::span<const ReviewMeasurementAnchor> supportingFaces = {}) {
  const glm::dvec2 viewportPixels(viewport.Size.x, viewport.Size.y);
  const auto screen = [&](const renderer::MeasurementProjectedPoint &point) {
    return ImVec2{viewport.Pos.x + static_cast<float>(point.screenPixels.x),
                  viewport.Pos.y + static_cast<float>(point.screenPixels.y)};
  };
  const auto project = [&](glm::dvec3 world) -> std::optional<ImVec2> {
    if (const auto point = renderer::ProjectMeasurementPoint(viewProjection, viewportPixels, world))
      return screen(*point);
    return std::nullopt;
  };
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const ImU32 backdrop = IM_COL32(10, 16, 22, 240);
  const ImU32 exitColor = IM_COL32(255, 204, 121, 255);
  std::optional<ImVec2> label;

  for (size_t index = 0; index < supportingFaces.size(); ++index) {
    if (const auto &face = supportingFaces[index].worldFace) {
      const auto tint = (index == 0 ? color : exitColor) & ~IM_COL32_A_MASK;
      for (size_t corner = 0; corner < face->size(); ++corner) {
        const auto edge = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels,
            MeasurementWorldPoint((*face)[corner]), MeasurementWorldPoint((*face)[(corner + 1) % face->size()]));
        if (edge)
          draw.AddLine(screen((*edge)[0]), screen((*edge)[1]), tint | IM_COL32(0, 0, 0, 145), 1.2f * dpi);
      }
    }
  }
  if (exit) {
    if (const auto interval = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels, entry, *exit)) {
      const auto a = screen((*interval)[0]);
      const auto b = screen((*interval)[1]);
      draw.AddLine(a, b, backdrop, 4.5f * dpi);
      draw.AddLine(a, b, color, 2.0f * dpi);
      label = ImVec2{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
      const glm::vec2 span(b.x - a.x, b.y - a.y);
      if (const float length = glm::length(span); length >= 26.0f * dpi) {
        const glm::vec2 along = span / length;
        const glm::vec2 across(-along.y, along.x);
        const glm::vec2 tip = glm::vec2(a.x, a.y) + span * 0.72f;
        const auto head = [&](float size, ImU32 tint) {
          const auto base = tip - along * size;
          const auto left = base - across * size * 0.5f;
          const auto right = base + across * size * 0.5f;
          draw.AddTriangleFilled({tip.x, tip.y}, {left.x, left.y}, {right.x, right.y}, tint);
        };
        head(11.0f * dpi, backdrop);
        head(8.0f * dpi, color);
      }
    }
  }
  if (const auto point = project(entry)) {
    draw.AddCircle(*point, 7.0f * dpi, backdrop, 0, 4.0f * dpi);
    draw.AddCircle(*point, 7.0f * dpi, color, 0, 1.7f * dpi);
    if (!label) label = point;
  }
  if (exit) {
    if (const auto point = project(*exit)) {
      const auto diamond = [&](float size, ImU32 tint) {
        draw.AddQuadFilled({point->x, point->y - size}, {point->x + size, point->y},
                           {point->x, point->y + size}, {point->x - size, point->y}, tint);
      };
      diamond(6.0f * dpi, backdrop);
      diamond(4.5f * dpi, exitColor);
      if (!label) label = point;
    }
  }
  return label;
}

void DrawProjectedMeasurementTriangle(ImDrawList &draw, const ImGuiViewport &viewport,
                                      const glm::dmat4 &viewProjection,
                                      const std::array<glm::dvec3, 3> &triangle, ImU32 color) {
  const glm::dvec2 viewportPixels(viewport.Size.x, viewport.Size.y);
  const auto screenPoint = [&](glm::dvec2 pixels) {
    return ImVec2{viewport.Pos.x + static_cast<float>(pixels.x),
                  viewport.Pos.y + static_cast<float>(pixels.y)};
  };
  // A convex triangle clipped by the six Vulkan clip planes has at most nine
  // corners. Clip before dividing by W so near-plane crossings stay bounded.
  constexpr size_t maxCorners = 9;
  std::array<glm::dvec4, maxCorners> polygon;
  size_t count = triangle.size();
  bool needsClipping = false;
  for (size_t i = 0; i < count; ++i) {
    const auto clip = viewProjection * glm::dvec4(triangle[i], 1.0);
    if (!std::isfinite(clip.x) || !std::isfinite(clip.y) ||
        !std::isfinite(clip.z) || !std::isfinite(clip.w))
      return;
    polygon[i] = clip;
    needsClipping |= std::abs(clip.x) > clip.w || std::abs(clip.y) > clip.w ||
                     clip.z < 0.0 || clip.z > clip.w;
  }
  const auto planeDistance = [](glm::dvec4 point, size_t plane) {
    if (plane < 4) {
      const double component = point[plane / 2];
      return point.w + (plane % 2 == 0 ? component : -component);
    }
    return plane == 4 ? point.z : point.w - point.z;
  };
  for (size_t plane = 0; needsClipping && plane < 6; ++plane) {
    std::array<glm::dvec4, maxCorners> clipped;
    size_t nextCount = 0;
    auto previous = polygon[count - 1];
    double previousDistance = planeDistance(previous, plane);
    if (!std::isfinite(previousDistance))
      return;
    for (size_t i = 0; i < count; ++i) {
      const auto current = polygon[i];
      const double distance = planeDistance(current, plane);
      if (!std::isfinite(distance))
        return;
      if ((previousDistance < 0.0 && distance > 0.0) ||
          (previousDistance > 0.0 && distance < 0.0)) {
        clipped[nextCount++] = glm::mix(previous, current, previousDistance / (previousDistance - distance));
      }
      if (distance >= 0.0)
        clipped[nextCount++] = current;
      previous = current;
      previousDistance = distance;
    }
    if (nextCount < 3)
      return;
    std::copy_n(clipped.begin(), nextCount, polygon.begin());
    count = nextCount;
  }

  std::array<ImVec2, maxCorners> projected;
  for (size_t i = 0; i < count; ++i) {
    if (polygon[i].w <= 0.0)
      return;
    const auto ndc = glm::clamp(glm::dvec2(polygon[i]) / polygon[i].w, -1.0, 1.0);
    // ImGui uses top-left pixels, matching a negative-height Vulkan viewport.
    projected[i] = screenPoint((glm::dvec2(0.5) + glm::dvec2(0.5, -0.5) * ndc) * viewportPixels);
  }
  float area = 0.0f;
  const ImVec2 origin = projected[0];
  for (size_t i = 1; i + 1 < count; ++i) {
    const auto a = projected[i], b = projected[i + 1];
    area += (a.x - origin.x) * (b.y - origin.y) - (a.y - origin.y) * (b.x - origin.x);
  }
  if (area == 0.0f)
    return;
  if (area < 0.0f)
    std::reverse(projected.begin(), projected.begin() + count);
  draw.AddConvexPolyFilled(projected.data(), static_cast<int>(count), color);
}

std::optional<ImVec2> DrawFittedCircleOverlay(ImDrawList &draw, const ImGuiViewport &viewport,
    const glm::dmat4 &viewProjection, std::span<const glm::dvec3> points,
    const renderer::ViewportMeasurementCircle &fit, ImU32 color, std::optional<size_t> selectedSample = std::nullopt) {
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  constexpr ImU32 outline = IM_COL32(11, 18, 24, 235);
  const glm::dvec2 viewportPixels(viewport.Size.x, viewport.Size.y);
  const ImRect clip(draw.GetClipRectMin(), draw.GetClipRectMax());
  const auto screenPoint = [&](glm::dvec2 pixels) {
    return ImVec2{viewport.Pos.x + static_cast<float>(pixels.x), viewport.Pos.y + static_cast<float>(pixels.y)};
  };
  const auto project = [&](glm::dvec3 world) -> std::optional<ImVec2> {
    const auto point = renderer::ProjectMeasurementPoint(viewProjection, viewportPixels, world);
    if (point && clip.Contains(screenPoint(point->screenPixels)))
      return screenPoint(point->screenPixels);
    return std::nullopt;
  };
  std::optional<ImVec2> labelAnchor;
  const auto stroke = [&](glm::dvec3 start, glm::dvec3 end, ImU32 tint, float width) {
    if (const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels, start, end)) {
      const auto a = screenPoint((*segment)[0].screenPixels), b = screenPoint((*segment)[1].screenPixels);
      draw.AddLine(a, b, outline, (width + 1.5f) * dpi);
      draw.AddLine(a, b, tint, width * dpi);
      const ImVec2 midpoint{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
      if (!labelAnchor && clip.Contains(midpoint))
        labelAnchor = midpoint;
    }
  };
  if (fit.valid()) {
    const auto basis = std::abs(fit.axis.y) < 0.9 ? glm::dvec3(0, 1, 0) : glm::dvec3(1, 0, 0);
    const auto tangent = glm::normalize(glm::cross(fit.axis, basis));
    const auto bitangent = glm::cross(fit.axis, tangent);
    constexpr int segments = 64;
    const auto start = fit.center + fit.radius * tangent;
    auto previous = start;
    for (int segment = 1; segment <= segments; ++segment) {
      const double angle = glm::radians(360.0) * segment / segments;
      const auto next = segment == segments ? start
          : fit.center + fit.radius * (std::cos(angle) * tangent + std::sin(angle) * bitangent);
      stroke(previous, next, color, 1.7f);
      previous = next;
    }
    stroke(fit.center, start, color, 1.2f);
    stroke(fit.center - fit.axis * (0.36 * fit.radius), fit.center + fit.axis * (0.72 * fit.radius),
           IM_COL32(170, 215, 255, 255), 1.25f);
    if (const auto center = project(fit.center)) {
      const float arm = 5.0f * dpi;
      draw.AddCircleFilled(*center, 4.0f * dpi, outline);
      draw.AddLine({center->x - arm, center->y}, {center->x + arm, center->y}, color, 1.8f * dpi);
      draw.AddLine({center->x, center->y - arm}, {center->x, center->y + arm}, color, 1.8f * dpi);
      labelAnchor = center;
    }
  }
  constexpr size_t maxMarkers = 192;
  const size_t stride = std::max(size_t{1}, (points.size() + maxMarkers - 1) / maxMarkers);
  for (size_t index = 0; index < points.size(); ++index) {
    const bool selected = selectedSample == index;
    if (index % stride != 0 && !selected)
      continue;
    if (const auto marker = project(points[index])) {
      draw.AddCircleFilled(*marker, (selected ? 5.0f : 3.25f) * dpi, outline);
      draw.AddCircleFilled(*marker, (selected ? 3.45f : 1.85f) * dpi,
                           selected ? IM_COL32(240, 249, 255, 255) : color);
      if (!labelAnchor) labelAnchor = marker;
    }
  }
  return labelAnchor;
}

void DrawDraftCircleDiameter(ImDrawList &draw, const renderer::ViewportMeasurementCircle &fit,
                             const renderer::MeasurementScale &scale, renderer::MeasurementDisplayUnit unit,
                             std::optional<ImVec2> anchor, ImU32 color) {
  if (!fit.valid() || !anchor)
    return;
  const auto label = "Fitted diameter  " + CircleDistanceLabel(
      2.0 * fit.radius * scale.metersPerRendererUnit.value_or(1.0), unit, scale.metersPerRendererUnit.has_value());
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const ImRect clip(draw.GetClipRectMin(), draw.GetClipRectMax());
  const auto text = ImGui::CalcTextSize(label.c_str());
  const ImVec2 boxSize{text.x + 12.0f * dpi, text.y + 6.0f * dpi};
  if (clip.GetWidth() < boxSize.x || clip.GetHeight() < boxSize.y)
    return;
  const ImVec2 topLeft{std::max(clip.Min.x, std::min(anchor->x + 9.0f * dpi, clip.Max.x - boxSize.x)),
                       std::max(clip.Min.y, std::min(anchor->y + 9.0f * dpi, clip.Max.y - boxSize.y))};
  draw.AddRectFilled(topLeft, {topLeft.x + boxSize.x, topLeft.y + boxSize.y}, IM_COL32(11, 18, 24, 235), 4.0f * dpi);
  draw.AddText({topLeft.x + 6.0f * dpi, topLeft.y + 3.0f * dpi}, color, label.c_str());
}
} // namespace

void GuiManager::drawSurfaceSelectionOverlay(
    const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection, ViewportTool tool,
    std::span<const std::array<glm::dvec3, 3>> triangles,
    std::span<const std::array<glm::dvec3, 2>> boundaryEdges,
    std::span<const std::array<glm::dvec3, 2>> nonManifoldEdges,
    const std::optional<std::array<glm::dvec3, 3>> &hover,
    std::span<const std::array<glm::dvec3, 2>> volumeOffendingEdges) const {
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || componentAlignmentOwnsViewport() ||
      tool != ViewportTool::Measure || !measurementSelectsSurfaces() ||
      clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;

  auto *viewport = ImGui::GetMainViewport();
  const glm::dvec2 viewportPixels(viewport->Size.x, viewport->Size.y);
  const auto screenPoint = [&](glm::dvec2 pixels) {
    return ImVec2{viewport->Pos.x + static_cast<float>(pixels.x),
                  viewport->Pos.y + static_cast<float>(pixels.y)};
  };
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  ImDrawList *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(min, max, true);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto savedFlags = draw->Flags;
  draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;

  // Do not stroke the tessellation's internal edges. A shared diagonal should
  // read as one selected surface, with its boundary shown independently.
  if (!showsMeasurementBoxPreview()) {
    for (const auto &triangle : triangles)
      DrawProjectedMeasurementTriangle(*draw, *viewport, viewProjection, triangle, kSurfaceSelectionFill);
  }
  if (hover)
    DrawProjectedMeasurementTriangle(*draw, *viewport, viewProjection, *hover, IM_COL32(159, 211, 252, 70));
  draw->Flags = savedFlags | ImDrawListFlags_AntiAliasedLines;
  const auto stroke = [&](glm::dvec3 a, glm::dvec3 b, ImU32 color, float width) {
    const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels, a, b);
    if (!segment)
      return;
    const auto start = screenPoint((*segment)[0].screenPixels);
    const auto end = screenPoint((*segment)[1].screenPixels);
    draw->AddLine(start, end, IM_COL32(11, 18, 24, 230), (width + 2.0f) * dpi);
    draw->AddLine(start, end, color, width * dpi);
  };
  if (hover) {
    for (size_t i = 0; i < hover->size(); ++i)
      stroke((*hover)[i], (*hover)[(i + 1) % hover->size()], kSurfaceHoverColor, 1.75f);
  }
  for (const auto &edge : volumeOffendingEdges)
    stroke(edge[0], edge[1], kSurfaceVolumeIssueColor, 2.4f);
  for (const auto &edge : boundaryEdges)
    stroke(edge[0], edge[1], kSurfaceBoundaryColor, 2.1f);
  for (const auto &edge : nonManifoldEdges)
    stroke(edge[0], edge[1], kSurfaceNonManifoldColor, 2.6f);
  if (!measurementCircleBoundaries_.empty() && measurementCircleBoundaryDeclaredScale_ == declaredMeasurementScale_) {
    const auto &boundary = measurementCircleBoundaries_[selectedMeasurementCircleBoundary_];
    const ImU32 color = boundary.fit.valid() ? ImGui::GetColorU32(ImGuiCol_CheckMark) : kSurfaceBoundaryColor;
    const auto anchor = DrawFittedCircleOverlay(*draw, *viewport, viewProjection, boundary.samples, boundary.fit, color);
    const auto scale = boundary.annotation ? AnnotationScale(*boundary.annotation) : boundary.scale;
    const auto *original = circleBoundaryRebindId_ ? measurementAnnotation(*circleBoundaryRebindId_) : nullptr;
    const auto unit = original ? RulerDisplayUnit(original->displayUnit).value_or(measurementDisplayUnit_) : measurementDisplayUnit_;
    DrawDraftCircleDiameter(*draw, boundary.fit, scale, unit, anchor, color);
  }
  draw->Flags = savedFlags;
  draw->PopClipRect();
}

void GuiManager::drawMeasurementRegionOverlay(
    const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection, ViewportTool tool,
    std::span<const glm::dvec2> framebufferPath, glm::dvec2 framebufferExtent,
    std::span<const std::array<glm::dvec3, 3>> clippedSourceTriangles,
    std::span<const std::array<glm::dvec3, 3>> clippedSolidBoundary) const {
  using renderer::MeasurementRegionMode;
  const auto mode = surfaceSelectionControls_.regionMode;
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || componentAlignmentOwnsViewport() ||
      tool != ViewportTool::Measure || !measurementSelectsSurfaces() ||
      mode == MeasurementRegionMode::Click || clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;

  auto *viewport = ImGui::GetMainViewport();
  const glm::dvec2 viewportSize(viewport->Size.x, viewport->Size.y);
  const glm::dvec2 viewportOrigin(viewport->Pos.x, viewport->Pos.y);
  const auto screenPoint = [&](glm::dvec2 viewPixels) {
    const auto point = viewportOrigin + viewPixels;
    return ImVec2{static_cast<float>(point.x), static_cast<float>(point.y)};
  };
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(min, max, true);
  const auto savedFlags = draw->Flags;
  draw->Flags |= ImDrawListFlags_AntiAliasedLines;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  constexpr ImU32 outline = IM_COL32(11, 18, 24, 232);

  if (mode == MeasurementRegionMode::Box) {
    const auto &box = surfaceSelectionControls_.regionBox;
    if (const auto gizmo = renderer::BuildMeasurementRegionBoxGizmo(box)) {
      if (showsMeasurementBoxPreview()) {
        draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;
        for (const auto &triangle : clippedSolidBoundary)
          DrawProjectedMeasurementTriangle(*draw, *viewport, viewProjection, triangle, kBoxClippedSolidFill);
        for (const auto &triangle : clippedSourceTriangles)
          DrawProjectedMeasurementTriangle(*draw, *viewport, viewProjection, triangle, kBoxClippedSurfaceFill);
        draw->Flags = savedFlags | ImDrawListFlags_AntiAliasedLines;
      }
      constexpr ImU32 boxColor = IM_COL32(214, 229, 241, 255);
      constexpr std::array axisColors{IM_COL32(248, 107, 108, 255), IM_COL32(111, 223, 144, 255),
                                      IM_COL32(102, 177, 255, 255)};
      constexpr std::array axisLabels{"X", "Y", "Z"};
      const auto project = [&](glm::dvec3 world) -> std::optional<ImVec2> {
        const auto point = renderer::ProjectMeasurementPoint(viewProjection, viewportSize, world);
        return point ? std::optional{screenPoint(point->screenPixels)} : std::nullopt;
      };
      const auto stroke = [&](glm::dvec3 a, glm::dvec3 b, ImU32 color, float width, bool border) {
        const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportSize, a, b);
        if (segment) {
          const auto start = screenPoint((*segment)[0].screenPixels);
          const auto end = screenPoint((*segment)[1].screenPixels);
          if (border)
            draw->AddLine(start, end, outline, (width + 2.0f) * dpi);
          draw->AddLine(start, end, color, width * dpi);
        }
      };

      // Draw faint rings in the same planes and at the same radii used by
      // the pointer handles. The solid diamonds are the editable ring points.
      constexpr int ringSegments = 32;
      constexpr double fullTurn = 6.2831853071795864769;
      for (size_t axis = 0; axis < axisColors.size(); ++axis) {
        const auto radial = gizmo->rotationRadials[axis];
        const auto tangent = glm::cross(gizmo->axes[static_cast<int>(axis)], radial);
        const ImU32 ringColor = (axisColors[axis] & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 105);
        auto previous = box.center + radial;
        for (int segment = 1; segment <= ringSegments; ++segment) {
          const double t = fullTurn * segment / ringSegments;
          const auto next = box.center + std::cos(t) * radial + std::sin(t) * tangent;
          stroke(previous, next, ringColor, 1.25f, false);
          previous = next;
        }
      }

      std::array<glm::dvec3, 8> corners;
      for (size_t corner = 0; corner < corners.size(); ++corner) {
        const glm::dvec3 side(corner & 1U ? 0.5 : -0.5, corner & 2U ? 0.5 : -0.5,
                              corner & 4U ? 0.5 : -0.5);
        corners[corner] = box.center + gizmo->axes * (side * box.dimensions);
      }
      for (size_t corner = 0; corner < corners.size(); ++corner) {
        for (size_t axis = 0; axis < axisColors.size(); ++axis) {
          const auto bit = size_t{1} << axis;
          if (!(corner & bit))
            stroke(corners[corner], corners[corner | bit], boxColor, 1.5f, true);
        }
      }
      for (size_t axis = 0; axis < axisColors.size(); ++axis)
        stroke(gizmo->faceCenters[2 * axis], gizmo->faceCenters[2 * axis + 1], axisColors[axis], 1.8f, true);

      for (size_t face = 0; face < gizmo->faceCenters.size(); ++face) {
        if (const auto marker = project(gizmo->faceCenters[face])) {
          const float x = marker->x, y = marker->y;
          const float outer = 6.5f * dpi, inner = 4.6f * dpi;
          draw->AddRectFilled({x - outer, y - outer}, {x + outer, y + outer}, outline, 2.0f * dpi);
          draw->AddRectFilled({x - inner, y - inner}, {x + inner, y + inner}, axisColors[face / 2], 1.0f * dpi);
          if (face % 2 == 1) {
            const ImVec2 label{x + outer + 3.0f * dpi, y - 0.5f * ImGui::GetTextLineHeight()};
            const auto name = axisLabels[face / 2];
            draw->AddText({label.x + dpi, label.y + dpi}, outline, name);
            draw->AddText(label, axisColors[face / 2], name);
          }
        }
      }
      for (size_t axis = 0; axis < axisColors.size(); ++axis) {
        if (const auto marker = project(box.center + gizmo->rotationRadials[axis])) {
          const float x = marker->x, y = marker->y;
          const float outer = 8.0f * dpi, inner = 5.5f * dpi;
          draw->AddQuadFilled({x, y - outer}, {x + outer, y}, {x, y + outer}, {x - outer, y}, outline);
          draw->AddQuadFilled({x, y - inner}, {x + inner, y}, {x, y + inner}, {x - inner, y}, axisColors[axis]);
        }
      }
      if (const auto center = project(box.center)) {
        const float x = center->x, y = center->y;
        const float r = 5.0f * dpi;
        draw->AddCircleFilled(*center, 9.0f * dpi, outline);
        draw->AddCircle(*center, 7.0f * dpi, boxColor, 0, 1.5f * dpi);
        draw->AddLine({x - r, y}, {x + r, y}, boxColor, 1.5f * dpi);
        draw->AddLine({x, y - r}, {x, y + r}, boxColor, 1.5f * dpi);
      }
    }
  } else if (framebufferPath.size() >= 2 && std::isfinite(framebufferExtent.x) &&
             std::isfinite(framebufferExtent.y) && framebufferExtent.x > 0.0 && framebufferExtent.y > 0.0) {
    const auto scale = viewportSize / framebufferExtent;
    const auto accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    if (mode == MeasurementRegionMode::Rectangle) {
      const auto start = framebufferPath.front(), end = framebufferPath.back();
      if (std::isfinite(start.x) && std::isfinite(start.y) && std::isfinite(end.x) && std::isfinite(end.y)) {
        const auto first = screenPoint(glm::min(start, end) * scale);
        const auto last = screenPoint(glm::max(start, end) * scale);
        draw->AddRectFilled(first, last, (accent & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 32));
        draw->AddRect(first, last, outline, 0.0f, 3.0f * dpi);
        draw->AddRect(first, last, accent, 0.0f, 1.5f * dpi);
      }
    } else {
      std::vector<ImVec2> lasso;
      lasso.reserve(framebufferPath.size());
      for (const auto point : framebufferPath) {
        if (std::isfinite(point.x) && std::isfinite(point.y))
          lasso.push_back(screenPoint(point * scale));
      }
      if (lasso.size() >= 2) {
        const auto flags = lasso.size() >= 3 ? ImDrawFlags_Closed : ImDrawFlags_None;
        draw->AddPolyline(lasso.data(), static_cast<int>(lasso.size()), outline, 3.2f * dpi, flags);
        // An unfilled contour accurately previews even-odd, self-crossing lassos.
        draw->AddPolyline(lasso.data(), static_cast<int>(lasso.size()), accent, 1.5f * dpi, flags);
      }
    }
  }
  draw->Flags = savedFlags;
  draw->PopClipRect();
}

void GuiManager::drawAngleMeasurementOverlay(
    const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection,
    std::span<const MeasurementCandidate> points, MeasurementMode mode,
    std::optional<size_t> activePoint, bool showReadout) const {
  const bool pointAngle = mode == MeasurementMode::PointAngle;
  const bool edgeAngle = mode == MeasurementMode::EdgeAngle;
  if ((!pointAngle && !edgeAngle && mode != MeasurementMode::FaceAngle) ||
      points.empty() || clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;

  auto *viewport = ImGui::GetMainViewport();
  const glm::dvec2 viewportPixels(viewport->Size.x, viewport->Size.y);
  const auto screenPoint = [&](const renderer::MeasurementProjectedPoint &point) {
    return ImVec2{viewport->Pos.x + static_cast<float>(point.screenPixels.x),
                  viewport->Pos.y + static_cast<float>(point.screenPixels.y)};
  };
  const auto project = [&](glm::dvec3 point) -> std::optional<ImVec2> {
    const auto projected = renderer::ProjectMeasurementPoint(viewProjection, viewportPixels, point);
    return projected ? std::optional{screenPoint(*projected)} : std::nullopt;
  };

  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  ImDrawList *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(min, max, true);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const ImU32 outline = IM_COL32(10, 16, 22, 240);
  const ImU32 firstColor = ImGui::GetColorU32(ImGuiCol_CheckMark);
  const ImU32 secondColor = IM_COL32(242, 176, 75, 255);
  const ImU32 angleColor = ImGui::GetColorU32(ImGuiCol_Text);
  const auto labelAt = [&](ImVec2 screen, const std::string &label, float dx, float dy) {
    // Leave offscreen markers unlabelled. The world lines still clip to the viewport.
    if (!ImRect(min, max).Contains(screen))
      return;
    const ImVec2 size = ImGui::CalcTextSize(label.c_str());
    const float width = std::min(size.x, std::max(0.0f, clipBounds.size.x - 8.0f * dpi));
    const float x = std::max(min.x + 4.0f * dpi, std::min(screen.x + dx * dpi, max.x - width - 4.0f * dpi));
    const float y = std::max(min.y + 2.0f * dpi, std::min(screen.y + dy * dpi, max.y - size.y - 2.0f * dpi));
    draw->AddRectFilled({x - 4.0f * dpi, y - 2.0f * dpi},
                        {x + width + 4.0f * dpi, y + size.y + 2.0f * dpi}, outline, 3.0f * dpi);
    ImGui::RenderTextEllipsis(draw, {x, y}, {x + width, y + size.y}, x + width,
                               label.c_str(), nullptr, nullptr);
  };
  const auto line = [&](glm::dvec3 a, glm::dvec3 b, ImU32 color, float width) {
    const auto projected = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels, a, b);
    if (!projected)
      return;
    const ImVec2 from = screenPoint((*projected)[0]);
    const ImVec2 to = screenPoint((*projected)[1]);
    draw->AddLine(from, to, outline, (width + 2.0f) * dpi);
    draw->AddLine(from, to, color, width * dpi);
  };

  if (pointAngle) {
    if (points.size() >= 2)
      line(points[1].worldPosition, points[0].worldPosition, firstColor, 2.0f);
    if (points.size() >= 3)
      line(points[1].worldPosition, points[2].worldPosition, secondColor, 2.0f);
  } else {
    for (size_t i = 0; i < points.size(); ++i) {
      const auto &pick = points[i];
      const ImU32 color = i == 0 ? firstColor : secondColor;
      const float width = activePoint == i ? 3.5f : 2.5f;
      if (edgeAngle && pick.worldEdge) {
        line((*pick.worldEdge)[0], (*pick.worldEdge)[1], color, width);
      } else if (!edgeAngle && pick.worldFace) {
        const auto &face = *pick.worldFace;
        const auto a = project(face[0]);
        const auto b = project(face[1]);
        const auto c = project(face[2]);
        if (a && b && c) {
          const float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
          const ImU32 fill = (color & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 46);
          if (area > 0.0f)
            draw->AddTriangleFilled(*a, *b, *c, fill);
          else if (area < 0.0f)
            draw->AddTriangleFilled(*a, *c, *b, fill);
        }
        for (size_t corner = 0; corner < face.size(); ++corner)
          line(face[corner], face[(corner + 1) % face.size()], color, width);
      }
    }
  }

  const auto measured = measureAngle(mode, points);
  if (measured) {
    const auto vertex = points[pointAngle ? 1 : 0].worldPosition;
    const glm::dvec4 clipVertex = viewProjection * glm::dvec4(vertex, 1.0);
    const glm::dvec4 clipStart = viewProjection * glm::dvec4(measured->startDirection, 0.0);
    const glm::dvec4 clipTangent = viewProjection * glm::dvec4(measured->arcTangent, 0.0);
    if (std::isfinite(clipVertex.w) && clipVertex.w > 0.0) {
      // Size the drawing in screen pixels without changing the world-space angle.
      const auto pixelsPerWorldUnit = [&](glm::dvec4 direction) {
        const glm::dvec2 derivative = (glm::dvec2(direction) -
            glm::dvec2(clipVertex) * (direction.w / clipVertex.w)) / clipVertex.w;
        return glm::length(derivative * viewportPixels * 0.5);
      };
      const double pixels = std::max(pixelsPerWorldUnit(clipStart), pixelsPerWorldUnit(clipTangent));
      if (std::isfinite(pixels) && pixels > 0.0) {
        double radius = 40.0 * dpi / pixels;
        const double depthChange = std::hypot(clipStart.w, clipTangent.w);
        if (depthChange > 0.0)
          radius = std::min(radius, 0.4 * clipVertex.w / depthChange);
        if (pointAngle) {
          const auto a = points[0].worldPosition - vertex;
          const auto c = points[2].worldPosition - vertex;
          radius = std::min(radius, 0.55 * std::min(glm::length(a), glm::length(c)));
        }
        if (std::isfinite(radius) && radius > 0.0) {
          const auto directionAt = [&](double t) {
            return std::cos(t) * measured->startDirection + std::sin(t) * measured->arcTangent;
          };
          if (!pointAngle) {
            // Bring the second edge direction or plane normal to the first pick.
            line(vertex, vertex + 1.35 * radius * directionAt(0.0), firstColor, 1.5f);
            line(vertex, vertex + 1.35 * radius * directionAt(measured->radians), secondColor, 1.5f);
          }
          constexpr int arcSteps = 28;
          auto prior = vertex + radius * directionAt(0.0);
          if (measured->radians > 0.0) {
            for (int step = 1; step <= arcSteps; ++step) {
              const auto sample = vertex + radius * directionAt(measured->radians * step / arcSteps);
              line(prior, sample, angleColor, 2.0f);
              prior = sample;
            }
          } else if (const auto zero = project(prior)) {
            draw->AddCircleFilled(*zero, 4.0f * dpi, outline);
            draw->AddCircleFilled(*zero, 2.3f * dpi, angleColor);
          }
          auto labelPoint = project(vertex + radius * directionAt(measured->radians * 0.5));
          if (!labelPoint)
            labelPoint = project(vertex);
          if (showReadout && labelPoint) {
            const char *description = pointAngle ? "Interior" : edgeAngle ? "Smaller edge angle" : "Smaller normal angle";
            labelAt(*labelPoint, std::string(description) + "  " + angleValueLabel(measured->radians), 10.0f, 10.0f);
          }
        }
      }
    }
  }

  for (size_t i = 0; i < points.size(); ++i) {
    const auto screen = project(points[i].worldPosition);
    if (!screen)
      continue;
    const bool vertex = pointAngle && i == 1;
    const ImU32 color = i == (pointAngle ? 2u : 1u) ? secondColor : firstColor;
    if (vertex) {
      const float x = screen->x, y = screen->y;
      draw->AddQuadFilled({x, y - 8.0f * dpi}, {x + 8.0f * dpi, y},
                          {x, y + 8.0f * dpi}, {x - 8.0f * dpi, y}, outline);
      draw->AddQuadFilled({x, y - 5.0f * dpi}, {x + 5.0f * dpi, y},
                          {x, y + 5.0f * dpi}, {x - 5.0f * dpi, y}, angleColor);
    } else {
      draw->AddCircleFilled(*screen, 6.0f * dpi, outline);
      draw->AddCircleFilled(*screen, 3.5f * dpi, color);
    }
    if (activePoint == i)
      draw->AddCircle(*screen, 10.0f * dpi, color, 0, 1.7f * dpi);
    if (!showReadout)
      continue;
    std::string label;
    if (pointAngle)
      label = vertex ? "Vertex B" : i == 0 ? "A" : "C";
    else if (edgeAngle)
      label = i == 0 ? "Edge A" : "Edge B";
    else
      label = i == 0 ? "Face A" : "Face B";
    if (activePoint == i && !points[i].occurrenceLabel.empty())
      label += "  |  " + points[i].occurrenceLabel;
    const bool secondArm = i == (pointAngle ? 2u : 1u);
    labelAt(*screen, label, 10.0f, secondArm ? 9.0f : -(ImGui::GetTextLineHeight() / dpi + 7.0f));
  }
  draw->PopClipRect();
}

void GuiManager::drawPlanarAreaOverlay(const GuiPanelBounds &clipBounds,
                                       const glm::dmat4 &viewProjection, bool active) const {
  auto *viewport = ImGui::GetMainViewport();
  const glm::dvec2 viewportPixels(viewport->Size.x, viewport->Size.y);
  const auto screenPoint = [&](glm::dvec2 pixels) {
    return ImVec2{viewport->Pos.x + static_cast<float>(pixels.x),
                  viewport->Pos.y + static_cast<float>(pixels.y)};
  };
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  ImDrawList *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(min, max, true);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto flags = draw->Flags;
  constexpr ImU32 outerColor = IM_COL32(94, 226, 235, 255);
  constexpr ImU32 holeColor = IM_COL32(252, 193, 100, 255);
  constexpr ImU32 candidateColor = IM_COL32(222, 241, 255, 235);
  const auto stroke = [&](glm::dvec3 a, glm::dvec3 b, ImU32 color, float width) {
    const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels, a, b);
    if (segment) {
      const auto first = screenPoint((*segment)[0].screenPixels);
      const auto second = screenPoint((*segment)[1].screenPixels);
      draw->AddLine(first, second, IM_COL32(13, 20, 31, 235), (width + 2.0f) * dpi);
      draw->AddLine(first, second, color, width * dpi);
    }
  };
  const auto marker = [&](glm::dvec3 world, ImU32 color, bool selected) {
    const auto position = renderer::ProjectMeasurementPoint(viewProjection, viewportPixels, world);
    if (!position)
      return;
    const ImVec2 center = screenPoint(position->screenPixels);
    const float radius = (selected ? 5.0f : 3.0f) * dpi;
    draw->AddCircleFilled(center, radius + dpi, IM_COL32(13, 20, 31, 235));
    draw->AddCircleFilled(center, radius, color);
  };

  const bool preview = active && measurementCandidate_ && canPlaceMeasurementPoint();
  const bool replacementPreview = preview && planarMovingVertex_;
  const auto *result = planarAreaResult();
  const bool valid = result && result->error == renderer::PlanarAreaError::None;
  const bool showFill = valid && !replacementPreview && !planarAreaNeedsRebind() && !measurementEditObservationChanged_;
  if (showFill) {
    draw->Flags &= ~ImDrawListFlags_AntiAliasedFill;
    for (const auto &triangle : result->fillTriangles) {
      DrawProjectedMeasurementTriangle(*draw, *viewport, viewProjection, triangle,
                                       IM_COL32(74, 195, 215, 72));
    }
  }
  draw->Flags = flags | ImDrawListFlags_AntiAliasedLines;
  for (size_t index = 0; index < planarOutline_.loops.size(); ++index) {
    const auto &loop = planarOutline_.loops[index];
    if (loop.vertices.empty())
      continue;
    const bool activeLoop = index == planarOutline_.activeLoop;
    const auto *projected = showFill ? &result->planarLoops[index] : nullptr;
    const size_t count = projected ? projected->size() : loop.vertices.size();
    const auto position = [&](size_t vertex) {
      if (replacementPreview && activeLoop && planarMovingVertex_ == vertex)
        return measurementCandidate_->worldPosition;
      return projected ? (*projected)[vertex] : loop.vertices[vertex].point.worldPosition;
    };
    const ImU32 color = index == 0 ? outerColor : holeColor;
    const float width = activeLoop ? 2.1f : 1.5f;
    for (size_t vertex = 1; vertex < count; ++vertex)
      stroke(position(vertex - 1), position(vertex), color, width);
    if (loop.closed && count > 2)
      stroke(position(count - 1), position(0), color, width);
    for (size_t vertex = 0; vertex < count; ++vertex) {
      const bool selected = activeLoop && planarSelectedVertex_ == vertex;
      const bool offender = result && !valid && result->offendingLoop == index && result->offendingVertex == vertex;
      const bool unresolved = MeasurementNeedsRebind(loop.vertices[vertex].status);
      marker(position(vertex), offender || unresolved ? kSurfaceNonManifoldColor : color,
             selected || offender || unresolved);
    }
    if (activeLoop && preview && !replacementPreview)
      stroke(position(count - 1), measurementCandidate_->worldPosition, candidateColor, 1.2f);
  }
  if (preview)
    marker(measurementCandidate_->worldPosition, candidateColor, true);
  draw->Flags = flags;
  draw->PopClipRect();
}

void GuiManager::drawMeasurementAnnotationsOverlay(const GuiPanelBounds &clipBounds,
                                                    const glm::dmat4 &viewProjection) const {
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || savedMeasurements_.empty() ||
      clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;
  auto *viewport = ImGui::GetMainViewport();
  const glm::dvec2 viewportPixels(viewport->Size.x, viewport->Size.y);
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(min, max, true);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  struct PendingLabel {
    ImVec2 anchor;
    std::string text;
  };
  std::vector<PendingLabel> labels;
  std::optional<PendingLabel> selectedLabel;
  const auto screenPoint = [&](const renderer::MeasurementProjectedPoint &point) {
    return ImVec2{viewport->Pos.x + static_cast<float>(point.screenPixels.x),
                  viewport->Pos.y + static_cast<float>(point.screenPixels.y)};
  };
  const auto project = [&](glm::dvec3 point) -> std::optional<ImVec2> {
    if (const auto projected = renderer::ProjectMeasurementPoint(viewProjection, viewportPixels, point))
      return screenPoint(*projected);
    return std::nullopt;
  };
  const auto drawAnnotation = [&](size_t index) {
    const auto &record = savedMeasurements_[index].record;
    if (!record.visible || measurementEditingIndex_ == index || (record.anchors.empty() && !record.regionBox))
      return;
    const bool stale = MeasurementNeedsRebind(record.status);
    const ImU32 color = stale ? IM_COL32(255, 180, 69, 255) : ImGui::GetColorU32(ImGuiCol_CheckMark);
    const ImU32 backdrop = IM_COL32(10, 16, 22, 240);
    std::optional<ImVec2> labelAnchor;
    const auto stroke = [&](glm::dvec3 from, glm::dvec3 to, ImU32 tint, float width) {
      const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels, from, to);
      if (!segment)
        return;
      const auto a = screenPoint((*segment)[0]);
      const auto b = screenPoint((*segment)[1]);
      draw->AddLine(a, b, backdrop, (width + 1.5f) * dpi);
      draw->AddLine(a, b, tint, width * dpi);
      if (!labelAnchor) {
        const ImVec2 center{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
        if (ImRect(min, max).Contains(center)) labelAnchor = center;
      }
    };
    if (record.kind == ReviewMeasurementKind::TwoPoint || record.kind == ReviewMeasurementKind::Chained) {
      double visibleSpan = -1.0;
      for (size_t i = 0; i < record.anchors.size(); ++i) {
        const auto world = MeasurementWorldPoint(record.anchors[i].worldPosition);
        if (const auto point = project(world)) {
          draw->AddCircleFilled(*point, 4.5f * dpi, backdrop);
          draw->AddCircleFilled(*point, 2.5f * dpi, color);
          if (!labelAnchor) labelAnchor = point;
        }
        if (i == 0)
          continue;
        const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels,
            MeasurementWorldPoint(record.anchors[i - 1].worldPosition), world);
        if (!segment)
          continue;
        const auto a = screenPoint((*segment)[0]);
        const auto b = screenPoint((*segment)[1]);
        draw->AddLine(a, b, backdrop, 4.0f * dpi);
        draw->AddLine(a, b, color, (selectedMeasurement_ == index ? 2.2f : 1.5f) * dpi);
        const ImVec2 center{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
        const double span = glm::length((*segment)[1].screenPixels - (*segment)[0].screenPixels);
        if (span > visibleSpan && ImRect(min, max).Contains(center)) {
          visibleSpan = span;
          labelAnchor = center;
        }
      }
    } else if (record.kind <= ReviewMeasurementKind::FaceAngle && !record.anchors.empty() && record.anchors.size() <= 3) {
      std::array<MeasurementCandidate, 3> points;
      std::ranges::transform(record.anchors, points.begin(), AnnotationCandidate);
      drawAngleMeasurementOverlay(clipBounds, viewProjection, std::span{points}.first(record.anchors.size()),
                                  static_cast<MeasurementMode>(record.kind), std::nullopt, false);
      const size_t vertex = record.kind == ReviewMeasurementKind::PointAngle && record.anchors.size() >= 2 ? 1 : 0;
      labelAnchor = project(points[vertex].worldPosition);
    } else if (record.thickness && record.anchors.size() == 2) {
      const auto faces = selectedMeasurement_ == index && !stale ? std::span{record.anchors} : std::span<const ReviewMeasurementAnchor>{};
      labelAnchor = DrawThicknessInterval(*draw, *viewport, viewProjection,
          MeasurementWorldPoint(record.anchors[0].worldPosition), MeasurementWorldPoint(record.anchors[1].worldPosition),
          color, faces);
    } else if (record.circle) {
      std::vector<glm::dvec3> samples;
      samples.reserve(record.anchors.size());
      for (const auto &anchor : record.anchors)
        samples.push_back(MeasurementWorldPoint(anchor.worldPosition));
      labelAnchor = DrawFittedCircleOverlay(*draw, *viewport, viewProjection, samples, StoredCircleFit(*record.circle), color);
    } else if (record.kind == ReviewMeasurementKind::PlanarArea && HasStoredPlanarOutline(record)) {
      const auto origin = MeasurementWorldPoint(record.anchors.front().worldPosition);
      const auto position = [&](size_t vertex) {
        auto world = MeasurementWorldPoint(record.anchors[vertex].worldPosition);
        switch (record.plane) {
        case util::ReviewMeasurementPlane::XY: world.z = origin.z; break;
        case util::ReviewMeasurementPlane::XZ: world.y = origin.y; break;
        case util::ReviewMeasurementPlane::YZ: world.x = origin.x; break;
        case util::ReviewMeasurementPlane::AsDrawn: break;
        }
        return world;
      };
      size_t first = 0;
      for (const auto count : record.loopVertexCounts) {
        const ImU32 tint = first == 0 || stale ? color : IM_COL32(163, 134, 249, 255);
        for (uint32_t vertex = 0; vertex < count; ++vertex)
          stroke(position(first + vertex), position(first + (vertex + 1) % count), tint, 1.65f);
        first += count;
      }
    } else if (IsMeshQuantity(record.kind)) {
      if (record.regionBox) {
        const renderer::MeasurementRegionBox box{MeasurementWorldPoint(record.regionBox->center),
            MeasurementWorldPoint(record.regionBox->rotationDegrees), MeasurementWorldPoint(record.regionBox->dimensions)};
        if (const auto axes = renderer::MeasurementRegionBoxAxes(box)) {
          std::array<glm::dvec3, 8> corners;
          for (size_t corner = 0; corner < corners.size(); ++corner) {
            const glm::dvec3 side(corner & 1U ? 0.5 : -0.5, corner & 2U ? 0.5 : -0.5, corner & 4U ? 0.5 : -0.5);
            corners[corner] = box.center + *axes * (box.dimensions * side);
          }
          for (size_t corner = 0; corner < corners.size(); ++corner)
            for (size_t bit = 1; bit < corners.size(); bit <<= 1)
              if (!(corner & bit)) stroke(corners[corner], corners[corner | bit], color, 1.6f);
        }
      }
      constexpr size_t maxFaceOutlines = 96;
      for (size_t index = 0; index < std::min(maxFaceOutlines, record.anchors.size()); ++index) {
        if (const auto &face = record.anchors[index].worldFace) {
          for (size_t corner = 0; corner < face->size(); ++corner)
            stroke(MeasurementWorldPoint((*face)[corner]), MeasurementWorldPoint((*face)[(corner + 1) % face->size()]), color, 1.15f);
        }
      }
    }
    if (!labelAnchor && !record.anchors.empty())
      labelAnchor = project(MeasurementWorldPoint(record.anchors.front().worldPosition));
    if (!labelAnchor || !ImRect(min, max).Contains(*labelAnchor))
      return;
    std::string label = record.name + "  |  " + AnnotationValueLabel(record);
    if (record.status != ReviewMeasurementStatus::Verified) {
      label += "  |  ";
      label += util::ReviewMeasurementStatusLabel(record.status);
    }
    if (selectedMeasurement_ == index)
      selectedLabel = PendingLabel{*labelAnchor, std::move(label)};
    else
      labels.push_back({*labelAnchor, std::move(label)});
  };
  for (size_t index = 0; index < savedMeasurements_.size(); ++index)
    if (selectedMeasurement_ != index) drawAnnotation(index);
  if (selectedMeasurement_ && *selectedMeasurement_ < savedMeasurements_.size())
    drawAnnotation(*selectedMeasurement_);

  // Several quantities can share the same faces or box. Place the selected
  // label first and give overlapping readouts the next free line nearby.
  std::vector<ImRect> occupied;
  const auto drawLabel = [&](const PendingLabel& label) {
    const auto size = ImGui::CalcTextSize(label.text.c_str());
    const float width = std::min(size.x, clipBounds.size.x - 8.0f * dpi);
    const float top = min.y + 2.0f * dpi;
    const float bottom = max.y - size.y - 2.0f * dpi;
    if (width <= 0.0f || top > bottom) return;
    const float x = std::max(min.x + 4.0f * dpi,
                             std::min(label.anchor.x - width * 0.5f, max.x - width - 4.0f * dpi));
    const float preferred = std::clamp(label.anchor.y + 10.0f * dpi, top, bottom);
    const auto bounds = [&](float y) {
      return ImRect{{x - 4.0f * dpi, y - 2.0f * dpi}, {x + width + 4.0f * dpi, y + size.y + 2.0f * dpi}};
    };
    const auto overlaps = [&](float y) {
      const auto rect = bounds(y);
      return std::ranges::any_of(occupied, [&rect](const auto& other) { return rect.Overlaps(other); });
    };
    const float lineHeight = size.y + 6.0f * dpi;
    float y = preferred;
    while (y <= bottom && overlaps(y)) y += lineHeight;
    if (y > bottom) {
      y = preferred - lineHeight;
      while (y >= top && overlaps(y)) y -= lineHeight;
      if (y < top) return;
    }
    const auto rect = bounds(y);
    occupied.push_back(rect);
    draw->AddRectFilled(rect.Min, rect.Max, IM_COL32(10, 16, 22, 240), 3.0f * dpi);
    ImGui::RenderTextEllipsis(draw, {x, y}, {x + width, y + size.y}, x + width,
                               label.text.data(), label.text.data() + label.text.size(), nullptr);
  };
  if (selectedLabel) drawLabel(*selectedLabel);
  for (const auto& label : labels) drawLabel(label);
  draw->PopClipRect();
}

void GuiManager::drawMeasurementThicknessOverlay(const GuiPanelBounds &clipBounds,
                                                const glm::dmat4 &viewProjection, bool active) const {
  const auto &preview = measurementThicknessPreview_;
  const auto entry = preview && preview->entry ? preview->entry
      : active && measurementCandidate_ ? std::optional{measurementCandidate_->worldPosition} : std::nullopt;
  if (!entry)
    return;
  auto *viewport = ImGui::GetMainViewport();
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  const ImU32 color = preview && preview->entry && !preview->distanceWorld ? IM_COL32(255, 163, 80, 255)
                                                                         : ImGui::GetColorU32(ImGuiCol_CheckMark);
  const auto faces = preview && preview->annotation ? std::span{preview->annotation->anchors}
                                                   : std::span<const ReviewMeasurementAnchor>{};
  draw->PushClipRect(min, max, true);
  const auto label = DrawThicknessInterval(*draw, *viewport, viewProjection, *entry,
                                           preview ? preview->exit : std::nullopt, color, faces);
  if (preview && preview->distanceWorld && label && ImRect(min, max).Contains(*label)) {
    const auto unit = measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_;
    const auto units = renderer::GetMeasurementDisplayUnits(unit, preview->scale.metersPerRendererUnit.has_value());
    const std::string text = "Thickness " + MeasurementMagnitudeLabel(
        *preview->distanceWorld * preview->scale.metersPerRendererUnit.value_or(1.0), units);
    const float dpi = ImGui::GetStyle().FontScaleDpi;
    const auto size = ImGui::CalcTextSize(text.c_str());
    const float width = std::min(size.x, clipBounds.size.x - 12.0f * dpi);
    if (width > 0.0f && clipBounds.size.y >= size.y + 8.0f * dpi) {
      const float x = std::max(min.x + 6.0f * dpi, std::min(label->x - width * 0.5f, max.x - width - 6.0f * dpi));
      const float y = std::max(min.y + 4.0f * dpi, std::min(label->y + 10.0f * dpi, max.y - size.y - 4.0f * dpi));
      draw->AddRectFilled({x - 4.0f * dpi, y - 2.0f * dpi}, {x + width + 4.0f * dpi, y + size.y + 2.0f * dpi},
                          IM_COL32(10, 16, 22, 240), 3.0f * dpi);
      ImGui::RenderTextEllipsis(draw, {x, y}, {x + width, y + size.y}, x + width,
                               text.data(), text.data() + text.size(), nullptr);
    }
  }
  draw->PopClipRect();
}

void GuiManager::drawMeasurementOverlay(const GuiPanelBounds &clipBounds,
                                        const glm::dmat4 &viewProjection,
                                        ViewportTool tool) const {
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || componentAlignmentOwnsViewport() ||
      clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f ||
      measurementSelectsSurfaces() || (!measurementsVisible_ && tool != ViewportTool::Measure))
    return;
  if (measurementProbesThickness()) {
    drawMeasurementThicknessOverlay(clipBounds, viewProjection, tool == ViewportTool::Measure);
    return;
  }
  if (measurementDraftMode() == MeasurementMode::PlanarArea) {
    drawPlanarAreaOverlay(clipBounds, viewProjection, tool == ViewportTool::Measure);
    return;
  }
  const auto &points = measurementPoints_;
  const auto mode = measurementDraftMode();
  const bool preview = tool == ViewportTool::Measure && measurementCandidate_ && canPlaceMeasurementPoint();
  if (mode == MeasurementMode::Circle) {
    std::vector<glm::dvec3> samples;
    samples.reserve(points.size() + static_cast<size_t>(preview));
    bool showFit = !measurementEditObservationChanged_;
    for (const auto &anchor : points) {
      samples.push_back(anchor.point.worldPosition);
      showFit &= !MeasurementNeedsRebind(anchor.status);
    }
    const auto fit = showFit ? renderer::FitViewportMeasurementCircle(samples) : renderer::ViewportMeasurementCircle{};
    auto selected = measurementSelectedAnchor_;
    if (preview && IsCircleRimSnap(measurementCandidate_->kind)) {
      if (measurementMovingAnchor_ && *measurementMovingAnchor_ < samples.size()) {
        selected = measurementMovingAnchor_;
        samples[*selected] = measurementCandidate_->worldPosition;
      } else {
        selected = samples.size();
        samples.push_back(measurementCandidate_->worldPosition);
      }
    }
    auto *viewport = ImGui::GetMainViewport();
    auto *draw = ImGui::GetBackgroundDrawList(viewport);
    const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
    const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
    draw->PushClipRect(min, max, true);
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const auto label = DrawFittedCircleOverlay(*draw, *viewport, viewProjection, samples, fit, color, selected);
    DrawDraftCircleDiameter(*draw, fit, measurementDraftScale(),
                            measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_, label, color);
    draw->PopClipRect();
    return;
  }
  if (isAngleMeasurement(mode)) {
    std::array<MeasurementCandidate, 3> anglePoints;
    size_t count = points.size();
    bool showReadout = !measurementEditObservationChanged_;
    for (size_t index = 0; index < count; ++index) {
      anglePoints[index] = points[index].point;
      if ((!preview || measurementMovingAnchor_ != index) && MeasurementNeedsRebind(points[index].status))
        showReadout = false;
    }
    auto activePoint = measurementSelectedAnchor_;
    if (preview) {
      const size_t index = measurementMovingAnchor_.value_or(count);
      anglePoints[index] = *measurementCandidate_;
      count = std::max(count, index + 1);
      activePoint = index;
    }
    drawAngleMeasurementOverlay(clipBounds, viewProjection, std::span{anglePoints}.first(count),
                                mode, activePoint, showReadout);
    return;
  }

  auto *viewport = ImGui::GetMainViewport();
  const auto project = [&](const MeasurementCandidate &point) -> std::optional<ImVec2> {
    const auto projected = renderer::ProjectMeasurementPoint(
        viewProjection, glm::dvec2(viewport->Size.x, viewport->Size.y), point.worldPosition);
    if (!projected)
      return std::nullopt;
    return ImVec2{viewport->Pos.x + static_cast<float>(projected->screenPixels.x),
                  viewport->Pos.y + static_cast<float>(projected->screenPixels.y)};
  };
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  ImDrawList *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(min, max, true);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto unit = measurementEditingIndex_ ? measurementEditDisplayUnit_ : measurementDisplayUnit_;
  const ImU32 accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
  const ImU32 outline = IM_COL32(10, 16, 22, 240);
  const auto marker = [&](ImVec2 screen, bool selected) {
    draw->AddCircleFilled(screen, 6.0f * dpi, outline);
    draw->AddCircleFilled(screen, 3.5f * dpi, accent);
    if (selected)
      draw->AddCircle(screen, 8.0f * dpi, accent, 0, 1.5f * dpi);
  };
  const auto line = [&](ImVec2 from, ImVec2 to, bool prospective) {
    draw->AddLine(from, to, outline, 4.0f * dpi);
    draw->AddLine(from, to, accent, (prospective ? 1.25f : 2.0f) * dpi);
  };
  const auto labelAt = [&](ImVec2 screen, const std::string &label) {
    const ImVec2 size = ImGui::CalcTextSize(label.c_str());
    const float x = std::max(min.x + 4.0f * dpi,
        std::min(screen.x + 12.0f * dpi, max.x - size.x - 12.0f * dpi));
    const float y = std::max(min.y,
        std::min(screen.y + 12.0f * dpi, max.y - size.y - 4.0f * dpi));
    draw->AddRectFilled({x - 4.0f * dpi, y - 2.0f * dpi},
                        {x + size.x + 4.0f * dpi, y + size.y + 2.0f * dpi}, outline, 3.0f * dpi);
    draw->AddText({x, y}, ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
  };
  const auto hover = preview ? project(*measurementCandidate_) : std::nullopt;
  const auto moving = hover ? measurementMovingAnchor_ : std::nullopt;
  std::optional<ImVec2> previous;
  for (size_t index = 0; index < points.size(); ++index) {
    const auto screen = moving == index ? std::nullopt : project(points[index].point);
    if (screen) {
      if (previous)
        line(*previous, *screen, false);
      marker(*screen, measurementSelectedAnchor_ == index);
    }
    previous = screen;
  }

  const auto midpoint = [](ImVec2 a, ImVec2 b) {
    return ImVec2{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
  };
  if (hover) {
    const auto scale = measurementDraftScale(&*measurementCandidate_);
    const auto previewSegment = [&](const MeasurementAnchor &anchor) {
      const auto screen = project(anchor.point);
      if (!screen)
        return;
      line(*screen, *hover, true);
      if (const auto distance = renderer::MeasureViewportDistance(
              anchor.point.worldPosition, measurementCandidate_->worldPosition,
              scale.metersPerRendererUnit.value_or(1.0)); distance && !MeasurementNeedsRebind(anchor.status)) {
        labelAt(midpoint(*screen, *hover),
                MeasurementLengthLabel(distance->distance, unit,
                                       scale.metersPerRendererUnit.has_value()));
      }
    };
    if (moving) {
      if (*moving > 0)
        previewSegment(points[*moving - 1]);
      if (*moving + 1 < points.size())
        previewSegment(points[*moving + 1]);
    } else if (!points.empty()) {
      previewSegment(points.back());
    }
    draw->AddCircle(*hover, 8.0f * dpi, outline, 0, 4.0f * dpi);
    draw->AddCircle(*hover, 8.0f * dpi, accent, 0, 2.0f * dpi);
    labelAt(*hover, std::string(MeasurementSnapLabel(measurementCandidate_->kind)) +
                    "  |  " + measurementCandidate_->occurrenceLabel);
  } else if (points.size() == 2 && canFinishMeasurement()) {
    const auto first = project(points.front().point);
    const auto last = project(points.back().point);
    if (first && last && ImRect(min, max).Contains(midpoint(*first, *last))) {
      const auto scale = measurementDraftScale();
      const auto distance = renderer::MeasureViewportDistance(points.front().point.worldPosition,
              points.back().point.worldPosition, scale.metersPerRendererUnit.value_or(1.0));
      if (distance)
        labelAt(midpoint(*first, *last), MeasurementLengthLabel(distance->distance,
            unit, scale.metersPerRendererUnit.has_value()));
    }
  }
  draw->PopClipRect();
}

void GuiManager::drawEditorStatusBar() {
  const auto& style = ImGui::GetStyle();
  const float padding = kEditorStatusPadding * style.FontScaleDpi;
  const float height = ImGui::GetTextLineHeight() + 2.f * padding;
  constexpr auto flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::GetStyleColorVec4(ImGuiCol_MenuBarBg));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {style.WindowPadding.x, padding});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  const bool visible = ImGui::BeginViewportSideBar("##EditorStatus", ImGui::GetMainViewport(),
                                                  ImGuiDir_Down, height, flags);
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor();
  if (visible) {
    const ImVec2 origin = ImGui::GetWindowPos();
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->AddLine(origin, {origin.x + ImGui::GetWindowWidth(), origin.y},
                      ImGui::GetColorU32(ImGuiCol_Border));

    const ImGuiIO& io = ImGui::GetIO();
    const std::string metrics = (explodedAssemblyUiState_.isExploded ? "Exploded    |    " : "") +
        std::string(renderer::renderTechniqueDisplayName(activeRenderEngine_)) +
        "    |    " + std::to_string(std::lround(io.DisplaySize.x * io.DisplayFramebufferScale.x)) +
        " x " + std::to_string(std::lround(io.DisplaySize.y * io.DisplayFramebufferScale.y));
    const ImVec2 textStart = ImGui::GetCursorScreenPos();
    const float textEnd = textStart.x + ImGui::GetContentRegionAvail().x;
    const float metricsX = textEnd - ImGui::CalcTextSize(metrics.c_str()).x;
    float statusEnd = textEnd;
    if (metricsX > textStart.x + 100.f * style.FontScaleDpi) {
      drawList->AddText({metricsX, textStart.y}, ImGui::GetColorU32(ImGuiCol_TextDisabled), metrics.c_str());
      statusEnd = metricsX - 2.f * style.ItemSpacing.x;
    }
    const ImVec2 statusLimit{statusEnd, textStart.y + ImGui::GetTextLineHeight()};
    const char* status = statusMessage_.empty() ? "Ready" : statusMessage_.c_str();
    ImGui::RenderTextEllipsis(drawList, textStart, statusLimit, statusEnd, status, nullptr, nullptr);
    if (!statusMessage_.empty() && ImGui::IsWindowHovered() &&
        ImGui::IsMouseHoveringRect(textStart, statusLimit))
      ShowWrappedTooltip(statusMessage_);
  }
  ImGui::End();
}

GuiWorkspaceLayout GuiManager::workspaceLayout(bool showSensors,
                                               bool showReplay) const {
  const auto *viewport =
      static_cast<const ImGuiViewportP *>(ImGui::GetMainViewport());
  const ImRect workArea = viewport->GetBuildWorkRect();
  auto layout = buildGuiWorkspaceLayout(
      {workArea.Min.x, workArea.Min.y}, {workArea.GetWidth(), workArea.GetHeight()},
      ImGui::GetStyle().FontScaleDpi, showSensors, showReplay);
  if (const auto* center = ImGui::DockBuilderGetCentralNode(ImHashStr(kEditorDockspace));
      center && center->Size.x > 0.0f && center->Size.y > 0.0f) {
    layout.center = {{center->Pos.x, center->Pos.y}, {center->Size.x, center->Size.y}};
  }
  return layout;
}

GuiPanelBounds GuiManager::drawEditorDockspace(bool showSensors, bool showReplay,
                                               bool resetLayout, bool dockVideo) {
  const auto* viewport = ImGui::GetMainViewport();
  const ImGuiID dockspace = ImHashStr(kEditorDockspace);
  constexpr auto flags = ImGuiDockNodeFlags_PassthruCentralNode | ImGuiDockNodeFlags_NoDockingOverCentralNode;
  if (resetLayout || !ImGui::DockBuilderGetNode(dockspace)) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace | flags);
    ImGui::DockBuilderSetNodePos(dockspace, viewport->WorkPos);
    ImGui::DockBuilderSetNodeSize(dockspace, viewport->WorkSize);
    const float panelWidth = std::clamp(380.0f * ImGui::GetStyle().FontScaleDpi /
                                           std::max(1.0f, viewport->WorkSize.x), 0.23f, 0.43f);
    const ImGuiID sidebar = ImGui::DockBuilderSplitNode(dockspace, ImGuiDir_Right, panelWidth, nullptr, nullptr);
    ImGuiID tools = sidebar;
    ImGuiID replay = sidebar;
    if (showSensors && showReplay)
      replay = ImGui::DockBuilderSplitNode(sidebar, ImGuiDir_Down, 0.40f, nullptr, &tools);
    ImGui::DockBuilderDockWindow("Scene Controls", tools);
    ImGui::DockBuilderDockWindow("Folder Assets", tools);
    ImGui::DockBuilderDockWindow(kRendererDiagnosticsWindow, tools);
    ImGui::DockBuilderDockWindow("Measurements", tools);
    ImGui::DockBuilderDockWindow("Align components", tools);
    ImGui::DockBuilderDockWindow("Exploded assembly", tools);
    ImGui::DockBuilderDockWindow("Assembly parts", tools);
    ImGui::DockBuilderDockWindow("IFC quantity takeoff", tools);
    ImGui::DockBuilderDockWindow("Coordination checks", tools);
    ImGui::DockBuilderDockWindow(kCameraPlacementWindow, tools);
    ImGui::DockBuilderDockWindow(kDatasetRecipeWindow, tools);
    ImGui::DockBuilderDockWindow(kCaptureJobsWindow, tools);
    ImGui::DockBuilderDockWindow(kDatasetReviewWindow, tools);
    ImGui::DockBuilderDockWindow(kAssistantSurfacesWindow, tools);
    ImGui::DockBuilderDockWindow(kVideoReviewWindow, tools);
    ImGui::DockBuilderDockWindow("Video export", tools);
    ImGui::DockBuilderDockWindow("Camera player", tools);
    ImGui::DockBuilderDockWindow(kBimEquipmentWindow, tools);
    ImGui::DockBuilderDockWindow(kPhotoRegistrationWindow, tools);
    ImGui::DockBuilderDockWindow("IFC Sources", tools);
    ImGui::DockBuilderDockWindow("Robot Sensors", tools);
    ImGui::DockBuilderDockWindow("BIM Twin Replay", replay);
    ImGui::DockBuilderFinish(dockspace);
  }
  if (dockVideo) {
    const auto windowDock = [](const char* title) {
      if (const auto* window = ImGui::FindWindowByName(title)) return window->DockId;
      if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr(title))) return settings->DockId;
      return ImGuiID{};
    };
    const auto inspector = windowDock("Scene Controls");
    const auto* node = ImGui::DockBuilderGetNode(inspector);
    if (!node || !node->IsLeafNode() || node->IsCentralNode()) {
      statusMessage_ = "Dock Scene Controls before arranging Video review beside it.";
    } else {
      const auto* parent = node->ParentNode;
      const auto video = windowDock(kVideoReviewWindow);
      if (!parent || parent->SplitAxis != ImGuiAxis_Y || parent->ChildNodes[0] != node ||
          !parent->ChildNodes[1] || parent->ChildNodes[1]->ID != video) {
        ImGuiID lower{};
        ImGui::DockBuilderSplitNode(inspector, ImGuiDir_Down, 0.42f, &lower, nullptr);
        ImGui::DockBuilderDockWindow(kVideoReviewWindow, lower);
        ImGui::DockBuilderFinish(dockspace);
      }
      statusMessage_ = "Docked Video review below Scene Controls.";
    }
  }
  ImGui::DockSpaceOverViewport(dockspace, viewport, flags);
  return {{viewport->WorkPos.x, viewport->WorkPos.y}, {viewport->WorkSize.x, viewport->WorkSize.y}};
}

bool GuiManager::beginWorkspacePanel(const char *name,
                                     const GuiPanelBounds &panel) const {
  ImGui::SetNextWindowPos({panel.position.x, panel.position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({panel.size.x, panel.size.y}, ImGuiCond_FirstUseEver);
  return ImGui::Begin(name);
}

void GuiManager::drawViewportNavigationOverlay(
    const GuiPanelBounds &workArea,
    const ViewportNavigationState &state,
    const std::function<void(CameraViewPreset)> &setViewPreset,
    const std::function<void(float, float)> &freeRotate,
    const std::function<void(float, float)> &panView,
    const std::function<void(CameraProjectionMode)> &setProjectionMode) {
  if (!initialized_)
    return;

  const float scale = ImGui::GetStyle().FontScaleDpi;
  const ImVec2 widgetSize{152.f * scale, 166.f * scale};
  if (workArea.size.x < widgetSize.x || workArea.size.y < widgetSize.y) return;
  const ImVec2 windowPos{workArea.position.x + std::max(0.f, workArea.size.x - widgetSize.x - 12.f * scale),
                         workArea.position.y + 9.f * scale};
  ImGui::SetNextWindowPos(windowPos, ImGuiCond_Always);
  ImGui::SetNextWindowSize(widgetSize, ImGuiCond_Always);
  ImGui::SetNextWindowBgAlpha(0.0f);

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  const ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking;
  if (ImGui::Begin("Viewport Navigation", nullptr, flags)) {
    ImDrawList *drawList = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 center{origin.x + widgetSize.x * 0.5f, origin.y + 99.f * scale};
    const float diskRadius = 64.f * scale;
    const bool orthographic =
        state.projectionMode == CameraProjectionMode::Orthographic;
    const glm::vec3 right = glm::normalize(
        glm::length(state.cameraRight) > 0.0001f ? state.cameraRight
                                                 : glm::vec3{1.0f, 0.0f, 0.0f});
    const glm::vec3 up = glm::normalize(glm::length(state.cameraUp) > 0.0001f
                                            ? state.cameraUp
                                            : glm::vec3{0.0f, 1.0f, 0.0f});
    const glm::vec3 forward =
        glm::normalize(glm::length(state.cameraForward) > 0.0001f
                           ? state.cameraForward
                           : glm::vec3{0.0f, 0.0f, -1.0f});
    const auto projectAxis = [&](const glm::vec3 &axis) {
      const float x = glm::dot(axis, right);
      const float y = -glm::dot(axis, up);
      const float length = std::sqrt(x * x + y * y);
      ImVec2 direction{0.0f, 0.0f};
      if (length > 0.0001f) {
        direction = {x / length, y / length};
      } else {
        direction = {0.0f, glm::dot(axis, forward) > 0.0f ? 1.0f : -1.0f};
      }
      const float radius = (17.f + 37.f * std::clamp(length, 0.0f, 1.0f)) * scale;
      return ImVec2(center.x + direction.x * radius,
                    center.y + direction.y * radius);
    };

    struct AxisEndpoint {
      const char *id;
      const char *label;
      const char *tooltip;
      glm::vec3 axis;
      ImU32 color;
      CameraViewPreset preset;
      bool positive;
      float depth;
      ImVec2 position;
      float radius;
      bool hovered{false};
    };

    std::array<AxisEndpoint, 6> endpoints{{
        {"##nav-axis-x-pos",
         "X",
         "Right view (+X)",
         {1.0f, 0.0f, 0.0f},
         IM_COL32(255, 78, 91, 255),
         CameraViewPreset::Right,
         true,
         0.0f,
         {},
         15.0f},
        {"##nav-axis-x-neg",
         "",
         "Left view (-X)",
         {-1.0f, 0.0f, 0.0f},
         IM_COL32(255, 78, 91, 255),
         CameraViewPreset::Left,
         false,
         0.0f,
         {},
         13.0f},
        {"##nav-axis-y-pos",
         "Y",
         "Top view (+Y)",
         {0.0f, 1.0f, 0.0f},
         IM_COL32(126, 220, 56, 255),
         CameraViewPreset::Top,
         true,
         0.0f,
         {},
         15.0f},
        {"##nav-axis-y-neg",
         "",
         "Bottom view (-Y)",
         {0.0f, -1.0f, 0.0f},
         IM_COL32(126, 220, 56, 255),
         CameraViewPreset::Bottom,
         false,
         0.0f,
         {},
         13.0f},
        {"##nav-axis-z-pos",
         "Z",
         "Front view (+Z)",
         {0.0f, 0.0f, 1.0f},
         IM_COL32(67, 140, 255, 255),
         CameraViewPreset::Front,
         true,
         0.0f,
         {},
         15.0f},
        {"##nav-axis-z-neg",
         "",
         "Back view (-Z)",
         {0.0f, 0.0f, -1.0f},
         IM_COL32(67, 140, 255, 255),
         CameraViewPreset::Back,
         false,
         0.0f,
         {},
         13.0f},
    }};

    for (auto &endpoint : endpoints) {
      endpoint.depth = glm::dot(endpoint.axis, forward);
      endpoint.position = projectAxis(endpoint.axis);
      endpoint.radius *= 0.78f * scale;
    }

    std::ranges::sort(endpoints,
                      [](const AxisEndpoint &lhs, const AxisEndpoint &rhs) {
                        return lhs.depth > rhs.depth;
                      });

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const auto distanceSquared = [](const ImVec2 &a, const ImVec2 &b) {
      const float dx = a.x - b.x;
      const float dy = a.y - b.y;
      return dx * dx + dy * dy;
    };
    const bool diskHovered =
        distanceSquared(mouse, center) <= diskRadius * diskRadius &&
        ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    bool axisHovered = false;
    for (const auto &endpoint : endpoints) {
      const float hoverRadius = endpoint.radius + 4.f * scale;
      axisHovered = axisHovered || distanceSquared(mouse, endpoint.position) <=
                                       hoverRadius * hoverRadius;
    }

    if (!axisHovered && diskHovered) {
      ImGui::SetCursorScreenPos(
          ImVec2(center.x - diskRadius, center.y - diskRadius));
      ImGui::InvisibleButton(
          "##viewport-nav-disk-drag",
          ImVec2(diskRadius * 2.f, diskRadius * 2.f),
          ImGuiButtonFlags_MouseButtonLeft |
              ImGuiButtonFlags_MouseButtonMiddle |
              ImGuiButtonFlags_MouseButtonRight);
      if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        ShowWrappedTooltip("Drag to rotate. Middle/right drag to pan.");
      }
      if ((ImGui::IsItemHovered() || ImGui::IsItemActive()) &&
          ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        viewportNavFreeRotateActive_ = true;
      }
      if ((ImGui::IsItemHovered() || ImGui::IsItemActive()) &&
          (ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
           ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        viewportNavPanActive_ = true;
      }
    }

    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      viewportNavFreeRotateActive_ = false;
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle) &&
        !ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
      viewportNavPanActive_ = false;
    }

    const ImVec2 navigationDragDelta = ImGui::GetIO().MouseDelta;
    if (viewportNavFreeRotateActive_ && freeRotate) {
      if (navigationDragDelta.x != 0.0f || navigationDragDelta.y != 0.0f) {
        freeRotate(navigationDragDelta.x, navigationDragDelta.y);
      }
    }
    if (viewportNavPanActive_ && panView) {
      if (navigationDragDelta.x != 0.0f || navigationDragDelta.y != 0.0f) {
        panView(navigationDragDelta.x, navigationDragDelta.y);
      }
    }

    if (diskHovered || axisHovered || viewportNavFreeRotateActive_ ||
        viewportNavPanActive_) {
      drawList->AddCircleFilled(center, diskRadius,
                                viewportNavPanActive_
                                    ? IM_COL32(212, 222, 234, 55)
                                    : IM_COL32(212, 222, 234, 34),
                                72);
    }
    drawList->AddCircle(center, 54.f * scale, IM_COL32(218, 229, 242, 92), 64, 1.2f * scale);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8.f * scale, 4.f * scale});
    ImGui::SetCursorScreenPos({origin.x + 6.f * scale, origin.y});
    ImGui::SetNextItemWidth(widgetSize.x - 12.f * scale);
    if (ImGui::BeginCombo("##viewport-camera", orthographic ? "Orthographic" : "Perspective")) {
      if (ImGui::Selectable("Perspective", !orthographic) && orthographic && setProjectionMode)
        setProjectionMode(CameraProjectionMode::Perspective);
      if (ImGui::Selectable("Orthographic", orthographic) && !orthographic && setProjectionMode)
        setProjectionMode(CameraProjectionMode::Orthographic);
      ImGui::SeparatorText("Direction");
      constexpr std::array directions{
          std::pair{"Top", CameraViewPreset::Top}, std::pair{"Bottom", CameraViewPreset::Bottom},
          std::pair{"Front", CameraViewPreset::Front}, std::pair{"Back", CameraViewPreset::Back},
          std::pair{"Left", CameraViewPreset::Left}, std::pair{"Right", CameraViewPreset::Right}};
      for (const auto& [label, preset] : directions)
        if (ImGui::Selectable(label) && setViewPreset)
          setViewPreset(preset);
      ImGui::EndCombo();
    }
    ImGui::PopStyleVar();

    for (const auto &endpoint : endpoints) {
      drawList->AddLine(center, endpoint.position, endpoint.color, 1.4f * scale);
    }

    const auto projectCubePoint = [&](const glm::vec3 &point) {
      const float kCubeScale = 18.f * scale;
      const float depth = glm::dot(point, forward);
      const float projectionScale =
          orthographic ? 1.0f
                       : 1.0f / std::clamp(1.0f - depth * 0.18f, 0.74f, 1.26f);
      return ImVec2(
          center.x + glm::dot(point, right) * kCubeScale * projectionScale,
          center.y - glm::dot(point, up) * kCubeScale * projectionScale);
    };

    const std::array<glm::vec3, 8> cubeCorners{{
        {-1.0f, -1.0f, -1.0f},
        {1.0f, -1.0f, -1.0f},
        {1.0f, 1.0f, -1.0f},
        {-1.0f, 1.0f, -1.0f},
        {-1.0f, -1.0f, 1.0f},
        {1.0f, -1.0f, 1.0f},
        {1.0f, 1.0f, 1.0f},
        {-1.0f, 1.0f, 1.0f},
    }};

    struct CubeFace {
      std::array<uint32_t, 4> cornerIndices{};
      glm::vec3 normal{0.0f};
      const char *label{""};
      float visibility{0.0f};
      float depth{0.0f};
      bool visible{false};
    };

    std::array<CubeFace, 6> cubeFaces{{
        {{{0u, 1u, 2u, 3u}}, {0.0f, 0.0f, -1.0f}, "BACK"},
        {{{4u, 7u, 6u, 5u}}, {0.0f, 0.0f, 1.0f}, "FRONT"},
        {{{0u, 3u, 7u, 4u}}, {-1.0f, 0.0f, 0.0f}, "LEFT"},
        {{{1u, 5u, 6u, 2u}}, {1.0f, 0.0f, 0.0f}, "RIGHT"},
        {{{0u, 4u, 5u, 1u}}, {0.0f, -1.0f, 0.0f}, "BOTTOM"},
        {{{3u, 2u, 6u, 7u}}, {0.0f, 1.0f, 0.0f}, "TOP"},
    }};

    bool hasVisibleCubeFace = false;
    float closestFaceVisibility = 1.0f;
    size_t closestFaceIndex = 0u;
    for (size_t faceIndex = 0; faceIndex < cubeFaces.size(); ++faceIndex) {
      auto &face = cubeFaces[faceIndex];
      face.visibility = glm::dot(face.normal, forward);
      face.visible = face.visibility < -0.001f;
      hasVisibleCubeFace = hasVisibleCubeFace || face.visible;
      face.depth = 0.0f;
      for (const uint32_t cornerIndex : face.cornerIndices) {
        face.depth += glm::dot(cubeCorners[cornerIndex], forward);
      }
      face.depth *= 0.25f;
      if (face.visibility < closestFaceVisibility) {
        closestFaceVisibility = face.visibility;
        closestFaceIndex = faceIndex;
      }
    }
    if (!hasVisibleCubeFace) {
      cubeFaces[closestFaceIndex].visible = true;
    }

    std::ranges::sort(cubeFaces, [](const CubeFace &lhs, const CubeFace &rhs) {
      return lhs.depth > rhs.depth;
    });

    for (const auto &face : cubeFaces) {
      if (!face.visible) {
        continue;
      }
      std::array<ImVec2, 4> points{};
      ImVec2 faceCenter{0.0f, 0.0f};
      for (size_t corner = 0; corner < points.size(); ++corner) {
        points[corner] =
            projectCubePoint(cubeCorners[face.cornerIndices[corner]]);
        faceCenter.x += points[corner].x;
        faceCenter.y += points[corner].y;
      }
      faceCenter.x *= 0.25f;
      faceCenter.y *= 0.25f;

      const float shade =
          std::clamp(0.72f - face.visibility * 0.16f, 0.55f, 0.92f);
      const auto channel = [shade](float value) {
        return static_cast<int>(std::clamp(value * shade, 0.0f, 255.0f));
      };
      const ImU32 fill =
          IM_COL32(channel(45.f), channel(57.f), channel(73.f), 246);
      drawList->AddQuadFilled(points[0], points[1], points[2], points[3], fill);
      drawList->AddQuad(points[0], points[1], points[2], points[3],
                        IM_COL32(171, 195, 223, 210), 1.2f);

      if (face.visibility == closestFaceVisibility) {
        const float labelSize = ImGui::GetFontSize() * .8f;
        auto* font = ImGui::GetFont();
        const ImVec2 textSize = font->CalcTextSizeA(labelSize, std::numeric_limits<float>::max(), 0.f, face.label);
        drawList->AddText(font, labelSize,
                          {faceCenter.x - textSize.x * .5f, faceCenter.y - textSize.y * .5f},
                          ImGui::GetColorU32(ImGuiCol_Text), face.label);
      }
    }

    for (auto &endpoint : endpoints) {
      const float hitRadius = endpoint.radius + 4.f * scale;
      ImGui::SetCursorScreenPos(ImVec2(endpoint.position.x - hitRadius,
                                       endpoint.position.y - hitRadius));
      ImGui::InvisibleButton(endpoint.id,
                             ImVec2(hitRadius * 2.0f, hitRadius * 2.0f));
      endpoint.hovered = ImGui::IsItemHovered();
      ShowItemTooltip(endpoint.tooltip);
      if (ImGui::IsItemClicked() && setViewPreset) {
        setViewPreset(endpoint.preset);
      }

      const float drawRadius =
          endpoint.radius + (endpoint.hovered ? 2.0f : 0.0f);
      if (endpoint.positive) {
        drawList->AddCircleFilled(endpoint.position, drawRadius, endpoint.color,
                                  32);
        if (endpoint.hovered) {
          drawList->AddCircle(endpoint.position, drawRadius + 3.0f,
                              IM_COL32(255, 255, 255, 240), 32, 2.0f);
        }
        const ImVec2 textSize = ImGui::CalcTextSize(endpoint.label);
        drawList->AddText(ImVec2(endpoint.position.x - textSize.x * 0.5f,
                                 endpoint.position.y - textSize.y * 0.5f),
                          endpoint.hovered ? IM_COL32(255, 255, 255, 255)
                                           : IM_COL32(8, 10, 14, 255),
                          endpoint.label);
      } else {
        drawList->AddCircleFilled(
            endpoint.position, drawRadius,
            IM_COL32(28, 32, 38, endpoint.hovered ? 170 : 82), 32);
        drawList->AddCircle(endpoint.position, drawRadius, endpoint.color, 32,
                            endpoint.hovered ? 2.8f : 2.0f);
      }
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
}

void GuiManager::drawOpenModelDialog(const GuiPanelBounds &workArea) {
  const bool opening = std::exchange(pendingOpenModel_, false);
  if (opening) {
    modelOpenPathDraft_ = modelPathInput_;
    ImGui::OpenPopup("Open model");
  }
  if (!ImGui::BeginPopupModal("Open model", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    return;

  const auto &style = ImGui::GetStyle();
  ImGui::TextUnformatted("Model path");
  ImGui::SetNextItemWidth(std::max(1.0f, std::min(workArea.size.x * .77f, 360.f * style.FontScaleDpi)));
  if (opening) {
    ImGui::SetKeyboardFocusHere();
    ImGui::SetNavCursorVisible(true);
  }
  const bool acceptPath = ImGui::InputTextWithHint("##OpenModelPath", "IFC, glTF, GLB, PLY, USD or VDB",
      &modelOpenPathDraft_, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
  ImGui::TextDisabled("Import scale  %s", ImportScaleLabel(importScale_).c_str());

  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const auto sameLineIfFits = [&](const char *label) {
    const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
      ImGui::SameLine();
  };
  bool refocus = false;
  if (ImGui::Button("Browse…")) {
    if (auto path = chooseModelFile()) {
      modelOpenPathDraft_ = std::move(*path);
      refocus = true;
    }
  }
  std::string path = TrimAscii(modelOpenPathDraft_);
  if (path.size() >= 2 && path.front() == '"' && path.back() == '"')
    path = path.substr(1, path.size() - 2);

  sameLineIfFits("Open");
  ImGui::BeginDisabled(path.empty());
  if (refocus) ImGui::SetKeyboardFocusHere();
  const bool openClicked = ImGui::Button("Open");
  ImGui::EndDisabled();
  sameLineIfFits("Cancel");
  const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
  if (cancel) {
    ImGui::CloseCurrentPopup();
  } else if (!path.empty() && (acceptPath || openClicked)) {
    modelPathInput_ = std::move(path);
    selectedSampleModelIndex_ = sampleModelIndexForPath(modelPathInput_);
    queueModelLoadRequest(modelPathInput_, importScale_, modelPathInput_);
    statusMessage_ = "Model load requested: " + modelPathInput_;
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndPopup();
}

void GuiManager::drawSceneControls(
    const container::scene::SceneGraph &sceneGraph,
    const std::function<void(ScenePrimitiveKind)> &addScenePrimitive,
    const TransformControls &cameraTransform,
    const std::function<void(const TransformControls &)> &applyCameraTransform,
    const TransformControls &sceneTransform,
    const std::function<void(const TransformControls &)> &applySceneTransform,
    const glm::vec3 &directionalLightPosition,
    const container::gpu::LightingData &lightingData,
    const std::vector<container::gpu::PointLightData> &pointLights,
    const std::vector<EditableLightEntity> &editableLights,
    EditableLightId selectedEditableLight,
    const std::function<void(EditableLightId)> &selectEditableLight,
    uint32_t selectedMeshNode, const BimInspectionState &bimInspection,
    const std::function<ViewpointSnapshotState()> &currentViewpoint,
    const std::function<bool(const ViewpointSnapshotState &)> &restoreViewpoint,
    uint32_t rootSceneNode,
    const std::function<void(uint32_t)> &selectMeshNode,
    const std::function<void(uint32_t)> &focusSceneNode,
    const std::function<void(uint32_t, bool)> &setSceneNodeVisible,
    const std::function<void(uint32_t, std::optional<uint32_t>)>
        &reparentSceneNode,
    const TransformControls &meshTransform,
    const std::function<void(uint32_t, const TransformControls &)>
        &applyMeshTransform,
    const std::function<void(uint32_t, bool)> &setSceneNodeSelectable,
    const std::function<void(uint32_t, bool)> &setSceneNodeHoverable,
    const GltfInspectorSource &gltfSource, std::string_view activeModelPath,
    bool showSensors, bool showReplay,
    const std::function<void(std::optional<uint32_t>)> &setSceneIsolation) {
  if (!initialized_)
    return;
  if (!sceneControlsVisible_) {
    const float minimumViewportWidth = 550.0f * ImGui::GetStyle().FontScaleDpi;
    sceneControlsVisible_ = workspaceLayout(showSensors, showReplay).center.size.x >=
                            minimumViewportWidth;
  }

  // The Scene Controls window and BIM tree can both be closed during a model
  // publication. Retire stale browser data before those drawing gates.
  const auto resetSelectionSets = [&] {
    bimSelectionSets_.clear();
    selectedBimSelectionSetIndex_ = -1;
    nextBimSelectionSetId_ = 1u;
  };
  const auto federationKey = bimInspection.federated ? bimInspection.federationWorkspaceKey : std::string_view{};
  if (bimSelectionSetFederationKey_ != federationKey) {
    resetSelectionSets();
    bimSelectionSetFederationKey_.assign(federationKey);
  }
  const void *metadataSource = BimElementMetadataSource(bimInspection);
  if (metadataSource != bimHardClashMetadataSource_ ||
      bimInspection.metadataRevision != bimHardClashMetadataRevision_) {
    bimHardClashMetadataSource_ = metadataSource;
    bimHardClashMetadataRevision_ = bimInspection.metadataRevision;
    bimHardClashFirstGroup_ = {};
    bimHardClashSecondGroup_ = {};
    bimHardClashRunRequest_.reset();
    bimHardClashCancelRequest_ = false;
    bimSunHoursDraft_.reset();
    bimSunHoursRunRequest_.reset();
    bimSunHoursCancelRequest_ = false;
  }
  bimElementSearchCache_.invalidateIfStale(
      metadataSource, bimInspection.metadataRevision, bimInspection.elements);
  if (bimRelationshipBrowserCache_.refresh(
          metadataSource, bimInspection.metadataRevision,
          bimInspection.hasScene ? bimInspection.relationshipGraph : nullptr)) {
    selectedBimStoreyRangeIndex_ = -1;
  }
  bimRelationshipBrowserCache_.selectObject(
      bimInspection.hasScene && bimInspection.hasSelection
          ? bimInspection.selectedObjectIndex
          : std::numeric_limits<uint32_t>::max());

  ControlsSection requestedSection = ControlsSection::None;
  std::optional<bool> expandControls;
  bool openModel = false, openMerge = false, saveAs = false, openImageExport = false;
  bool pickFile = false, pickFolder = false, resetLayout = false, dockVideo = false;
  bool focusViewport = std::exchange(pendingKeyboardViewportFocus_, false);
  const auto navigate = [&](ControlsSection section) {
    requestedSection = section;
    expandControls = true;
  };
  const auto requestEngine = [&](const RenderEngineOption& option) {
    pendingRenderEngineChange_ = option.id;
    if (option.id != container::renderer::RenderTechniqueId::RayTracing)
      statusMessage_ = "Rendering engine change pending: " + option.label;
  };
  if (ImGui::BeginMainMenuBar()) {
    if (std::exchange(pendingKeyboardFileMenu_, false)) {
      ImGui::OpenPopup("File");
      ImGui::SetNavCursorVisible(true);
    }
    if (ImGui::BeginMenu("File")) {
      const bool projectIdle = !reviewProjectUiState_.busy && !reviewProjectRequest_;
      const bool canSaveProject = projectIdle && reviewProjectUiState_.canSave;
      if (ImGui::MenuItem("Open Project…", nullptr, false, projectIdle))
        openReviewProjectFileDialog(ReviewProjectCommand::Open);
      if (ImGui::MenuItem("Save Project", nullptr, false, canSaveProject)) {
        if (reviewProjectUiState_.path.empty())
          openReviewProjectFileDialog(ReviewProjectCommand::Save);
        else
          reviewProjectRequest_ = ReviewProjectRequest{ReviewProjectCommand::Save, reviewProjectUiState_.path, {}};
      }
      ShowItemTooltip("Save source references and review context. Source asset edits use a model export.");
      if (ImGui::MenuItem("Save Project As…", nullptr, false, canSaveProject))
        openReviewProjectFileDialog(ReviewProjectCommand::Save);
      if (ImGui::MenuItem("Collect Project…", nullptr, false, projectIdle))
        openReviewHandoff();
      ShowItemTooltip("Preview and collect the last saved project, or verify a handoff folder.");
      if (ImGui::MenuItem("Project sources"))
        openReviewProjectSources();
      if (ImGui::MenuItem("Project Recovery…"))
        openReviewRecoveryCenter(true);
      ImGui::Separator();
      if (ImGui::MenuItem("Open file…")) pickFile = true;
      if (ImGui::MenuItem("Open folder…")) pickFolder = true;
      if (ImGui::MenuItem("Open by path…", "Ctrl+O")) openModel = true;
      if (ImGui::MenuItem("Merge glTF...")) openMerge = true;
      if (ImGui::MenuItem("Merge BCF review archives…")) openBcfArchiveMerge();
      ImGui::Separator();
      if (reviewRecoveryUiState_.nativeSceneDirty)
        ImGui::TextDisabled("Unsaved glTF edits. Use Save scene as... to export.");
      if (ImGui::MenuItem("Save scene", "Ctrl+S", false, !savedScenePath_.empty()))
        sceneSaveRequest_ = savedScenePath_;
      if (ImGui::MenuItem("Save scene as...")) saveAs = true;
      if (ImGui::MenuItem("Export image…", "Ctrl+Shift+E")) openImageExport = true;
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
      ImGui::SeparatorText(historyScopeName(editorHistory_.scope));
      if (ImGui::MenuItem("Undo", "Ctrl+Z", false, editorHistory_.canUndo))
        requestEditorHistory(EditHistoryRequest::Undo);
      if (ImGui::MenuItem("Redo", "Ctrl+Y", false, editorHistory_.canRedo))
        requestEditorHistory(EditHistoryRequest::Redo);
      ImGui::EndMenu();
    }
    reviewSceneObjectControls_.drawCreateMenu();
    if (ImGui::BeginMenu("View")) {
      if (ImGui::MenuItem("Scene controls", nullptr, *sceneControlsVisible_))
        expandControls = !*sceneControlsVisible_;
      if (ImGui::MenuItem("Scene hierarchy")) navigate(ControlsSection::Hierarchy);
      if (ImGui::MenuItem("Selected object")) navigate(ControlsSection::Selection);
      if (ImGui::MenuItem("Materials")) navigate(ControlsSection::Material);
      if (ImGui::MenuItem("BIM inspection", nullptr, false, bimInspection.hasScene))
        navigate(ControlsSection::Bim);
      if (ImGui::MenuItem("IFC Sources"))
        openIfcSources();
      if (ImGui::MenuItem("Site Map"))
        openIfcSiteMap();
      if (ImGui::MenuItem("Survey Registration"))
        openSurveyRegistration();
      if (ImGui::MenuItem(kPhotoRegistrationWindow))
        openPhotoRegistration();
      if (ImGui::MenuItem("Find BIM element", "Ctrl+F", false, bimInspection.hasScene))
        navigate(ControlsSection::BimFind);
      if (ImGui::MenuItem("BIM properties", "Ctrl+Shift+P", false, bimInspection.hasScene))
        navigate(ControlsSection::BimProperties);
      if (ImGui::MenuItem("BIM viewpoints", "Ctrl+Shift+V", false, bimInspection.hasScene))
        navigate(ControlsSection::BimViewpoints);
      if (!bimInspection.hasScene) ImGui::TextDisabled("Load a BIM model to use its review tools.");
      if (ImGui::MenuItem("Measurements", "Ctrl+Shift+M", measurementsVisible_)) {
        measurementsVisible_ = !measurementsVisible_;
        measurementsFocusRequested_ = measurementsVisible_;
      }
      if (ImGui::MenuItem("Inspection sheet"))
        openReviewInspectionSheet();
      if (ImGui::MenuItem("Align components"))
        openComponentAlignment();
      if (ImGui::MenuItem("Exploded assembly"))
        openExplodedAssembly();
      if (ImGui::MenuItem("Assembly parts"))
        openAssemblyParts();
      if (ImGui::MenuItem("IFC quantity takeoff", nullptr, bimTakeoffVisible_)) openBimTakeoff();
      if (ImGui::MenuItem("Coordination checks", nullptr, coordinationVisible_)) openBimCoordination();
      if (ImGui::MenuItem(kCameraPlacementWindow, nullptr, cameraPlacementVisible_)) {
        cameraPlacementVisible_ = !cameraPlacementVisible_;
        cameraPlacementFocus_ = cameraPlacementVisible_;
      }
      if (ImGui::MenuItem(kDatasetRecipeWindow, nullptr, datasetRecipeVisible_))
        setDatasetRecipeVisible(!datasetRecipeVisible_);
      if (ImGui::MenuItem(kCaptureJobsWindow, nullptr, captureJobsVisible_))
        setCaptureJobsVisible(!captureJobsVisible_);
      if (ImGui::MenuItem(kDatasetReviewWindow, nullptr, datasetReviewVisible_))
        setDatasetReviewVisible(!datasetReviewVisible_);
      if (ImGui::MenuItem(kAssistantSurfacesWindow, nullptr, assistantSurfacesVisible_)) {
        assistantSurfacesVisible_ = !assistantSurfacesVisible_;
        assistantSurfacesFocus_ = assistantSurfacesVisible_;
      }
      if (ImGui::MenuItem(kVideoReviewWindow, nullptr, videoPlayer_.visible()))
        videoPlayer_.setVisible(!videoPlayer_.visible());
      if (ImGui::MenuItem("Dock Video below Scene Controls", nullptr, false, videoPlayer_.visible())) {
        dockVideo = true;
        expandControls = true;
      }
      if (ImGui::MenuItem("Video export", nullptr, videoExportVisible_))
        setVideoExportVisible(!videoExportVisible_);
      if (ImGui::MenuItem("Camera player", nullptr, liveCamerasVisible_))
        setLiveCamerasVisible(!liveCamerasVisible_);
      if (ImGui::MenuItem(kReviewSceneObjectWindow, nullptr, reviewSceneObjectControls_.visible()))
        reviewSceneObjectControls_.setVisible(!reviewSceneObjectControls_.visible());
      if (ImGui::MenuItem(kBimEquipmentWindow, nullptr, bimEquipmentVisible_))
        setBimEquipmentVisible(!bimEquipmentVisible_);
      ImGui::Separator();
      if (ImGui::MenuItem("Focus viewport", "F4")) focusViewport = true;
      if (ImGui::MenuItem("Folder Assets", nullptr, modelFolderVisible_)) modelFolderVisible_ = !modelFolderVisible_;
      if (ImGui::MenuItem("Renderer Diagnostics", kRendererDiagnosticsShortcut))
        openRendererDiagnostics();
      const auto placeDiagnostics = [&](RendererDiagnosticsWindowAction action) {
        rendererDiagnosticsWindowAction_ = action;
        openRendererDiagnostics();
      };
      if (ImGui::MenuItem("Float Renderer Diagnostics")) {
        placeDiagnostics(RendererDiagnosticsWindowAction::Float);
      }
      ShowItemTooltip("Open Diagnostics in a floating panel centered in the editor.");
      if (ImGui::MenuItem("Dock Renderer Diagnostics"))
        placeDiagnostics(RendererDiagnosticsWindowAction::Dock);
      ShowItemTooltip("Return Diagnostics to its tools dock.");
      if (rendererDiagnosticsExpandedFrom_) {
        if (ImGui::MenuItem("Restore Renderer Diagnostics"))
          placeDiagnostics(RendererDiagnosticsWindowAction::Restore);
        ShowItemTooltip("Restore the panel's previous position and size or dock.");
      } else {
        if (ImGui::MenuItem("Expand Renderer Diagnostics"))
          placeDiagnostics(RendererDiagnosticsWindowAction::Expand);
        ShowItemTooltip("Fill the editor workspace with Diagnostics.");
      }
      if (ImGui::MenuItem("Reset workspace layout")) resetLayout = true;
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Render")) {
      for (const auto& option : renderEngineOptions_) {
        const bool selected = option.id == activeRenderEngine_;
        if (ImGui::MenuItem(option.label.c_str(), nullptr, selected, option.available) && !selected)
          requestEngine(option);
        if (!option.available && !option.unavailableReason.empty())
          ShowItemTooltip(option.unavailableReason, ImGuiHoveredFlags_AllowWhenDisabled);
      }
      ImGui::Separator();
      if (ImGui::MenuItem("Render settings")) navigate(ControlsSection::Rendering);
      if (ImGui::MenuItem("Reload shaders", "F5")) shaderReloadRequested_ = true;
      ImGui::EndMenu();
    }

    const std::string_view documentPath = reviewProjectUiState_.path.empty() ? activeModelPath : reviewProjectUiState_.path;
    const auto divider = documentPath.find_last_of("/\\");
    std::string documentName(divider == std::string_view::npos ? documentPath : documentPath.substr(divider + 1));
    if (documentName.empty() && (reviewRecoveryUiState_.dirty || reviewRecoveryUiState_.recovered))
      documentName = "Review project";
    if (reviewRecoveryUiState_.recovered) documentName += " (Recovered)";
    if (reviewRecoveryUiState_.dirty) documentName += "   Review *";
    if (reviewRecoveryUiState_.nativeSceneDirty) documentName += "   glTF *";
    if (!documentName.empty()) {
      const auto spacing = ImGui::GetStyle().ItemSpacing.x;
      const auto right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - spacing;
      const auto width = ImGui::CalcTextSize(documentName.c_str()).x;
      if (right - width > ImGui::GetCursorPosX() + spacing) {
        ImGui::SameLine(right - width);
        ImGui::TextUnformatted(documentName.c_str());
        if (ImGui::IsItemHovered()) {
          std::string summary(documentPath);
          const char *reviewState = reviewRecoveryUiState_.recovered ? "Recovered review edits awaiting manual save"
              : reviewRecoveryUiState_.dirty ? "Unsaved review edits" : nullptr;
          if (reviewState) {
            if (!summary.empty()) summary += '\n';
            summary += reviewState;
          }
          if (reviewRecoveryUiState_.nativeSceneDirty) {
            if (!summary.empty()) summary += '\n';
            summary += "Unsaved native glTF edits. Use File > Save scene as... to export the scene.";
          }
          ShowWrappedTooltip(summary);
        }
      }
    }
    ImGui::EndMainMenuBar();
  }
  if (focusViewport) {
    ImGui::SetWindowFocus(nullptr);
    ImGui::SetNavCursorVisible(false);
  }
  if (pickFile) {
    if (auto path = chooseModelFile()) {
      modelPathInput_ = std::move(*path);
      selectedSampleModelIndex_ = sampleModelIndexForPath(modelPathInput_);
      queueModelLoadRequest(modelPathInput_, importScale_, modelPathInput_);
    }
  }
  if (pickFolder) chooseModelFolder();
  if (resetLayout) {
    expandControls = true;
    rendererDiagnosticsExpandedFrom_.reset();
    rendererDiagnosticsLastDockId_ = 0;
  }
  pendingOpenModel_ |= openModel;
  pendingMergeModel_ |= openMerge;
  pendingSaveAs_ |= saveAs;
  pendingImageExport_ |= openImageExport;
  if (requestedSection != ControlsSection::None) pendingEditorSection_ = requestedSection;
  if (!bimInspection.hasScene && (pendingEditorSection_ == ControlsSection::BimFind ||
      pendingEditorSection_ == ControlsSection::BimProperties || pendingEditorSection_ == ControlsSection::BimViewpoints)) {
    statusMessage_ = "Load a BIM model to use its element search, properties and viewpoints.";
    pendingEditorSection_ = ControlsSection::None;
  }
  // Selecting a different dock tab can take a frame before the inspector
  // becomes visible. Keep its menu action pending until it can draw it.
  if (pendingMergeModel_ || pendingSaveAs_ || pendingImageExport_ || pendingEditorSection_ != ControlsSection::None)
    expandControls = true;
  const auto workArea = drawEditorDockspace(showSensors, showReplay, resetLayout, dockVideo);
  drawModelFolderBrowser(activeModelPath);
  drawBcfArchiveMerge();
  drawReviewProjectSources(workArea);
  drawReviewInspectionSheet(workArea);
  drawComponentAlignment(workArea);
  drawExplodedAssembly(workArea);
  drawAssemblyParts(workArea);
  drawBimTakeoff();
  drawBimCoordination();
  drawIfcSources(workArea);
  drawIfcSiteMap(workArea);
  drawSurveyRegistration(workArea);
  drawDatasetRecipePanel();
  drawBimEquipmentPanel();
  drawReviewProjectFileDialog();
  drawReviewHandoff();
  drawReviewProjectRelinkDialog();
  drawReviewRecoveryCenter(workArea);
  drawOpenModelDialog(workArea);
  const auto drawOutputPanels = [&] {
    drawRendererTelemetryWindow(workArea);
    drawAssistantSurfacesPanel();
    drawDatasetCapturePanels();
  };
  const auto* viewport = ImGui::GetMainViewport();
  const float scale = ImGui::GetStyle().FontScaleDpi;

  if (expandControls)
    sceneControlsVisible_ = *expandControls;
  if (!*sceneControlsVisible_) {
    drawOutputPanels();
    return;
  }

  const glm::vec2 workPosition = workArea.position;
  const float inspectorWidth = std::clamp(workArea.size.x * 0.57f,
                                         390.0f * scale, 550.0f * scale);
  const glm::vec2 workSize{
      std::min(inspectorWidth, workArea.size.x), workArea.size.y};
  const GuiPanelBounds defaults = constrainGuiPanelToWorkArea(
      workPosition, workSize,
      {workPosition + glm::vec2(12.0f * scale),
       {std::min(390.0f * scale, workSize.x),
        std::min(660.0f * scale, workSize.y * 0.88f)}});
  const GuiPanelBounds limits = constrainGuiPanelToWorkArea(
      workPosition, workSize, {workPosition, workSize});
  ImGui::SetNextWindowPos(ImVec2(defaults.position.x, defaults.position.y),
                          ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(defaults.size.x, defaults.size.y),
                           ImGuiCond_FirstUseEver);
  if (expandControls.value_or(false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  const bool controlsVisible = ImGui::Begin("Scene Controls", &*sceneControlsVisible_,
                                           ImGuiWindowFlags_MenuBar);
  if (!controlsVisible) {
    ImGui::End();
    drawOutputPanels();
    return;
  }
  openMerge = std::exchange(pendingMergeModel_, false);
  saveAs = std::exchange(pendingSaveAs_, false);
  openImageExport = std::exchange(pendingImageExport_, false);
  requestedSection = std::exchange(pendingEditorSection_, ControlsSection::None);
  if (saveAs) ImGui::OpenPopup("Save scene as");
  if (ImGui::BeginPopupModal("Save scene as", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::SetNextItemWidth(std::min(workSize.x * .75f, 360.f * ImGui::GetStyle().FontScaleDpi));
    if (saveAs) ImGui::SetKeyboardFocusHere();
    ImGui::InputText("Save path (.glb / .gltf)", &sceneSavePathInput_);
    ImGui::BeginDisabled(sceneSavePathInput_.empty());
    if (ImGui::Button("Save")) {
      sceneSaveRequest_ = sceneSavePathInput_;
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
  if (ImGui::BeginMenuBar()) {
    if (ImGui::BeginMenu("Go to")) {
      const auto sectionItem = [&](const char* label, ControlsSection section) {
        if (ImGui::MenuItem(label)) requestedSection = section;
      };
      sectionItem("Import / save", ControlsSection::Project);
      if (ImGui::MenuItem("glTF scenes", nullptr, false,
                          !gltfSceneControls_.names.empty()))
        requestedSection = ControlsSection::GltfScene;
      if (gltfSceneControls_.names.empty())
        ShowItemTooltip("Load a glTF asset to choose its scenes.",
                        ImGuiHoveredFlags_AllowWhenDisabled);
      sectionItem("Scene hierarchy", ControlsSection::Hierarchy);
      sectionItem("Selected object", ControlsSection::Selection);
      sectionItem("Materials and resources", ControlsSection::Material);
      if (ImGui::MenuItem("Material variants", nullptr, false,
                          !materialVariantControls_.names.empty()))
        requestedSection = ControlsSection::Variants;
      if (materialVariantControls_.names.empty())
        ShowItemTooltip("Load a glTF asset with material variants to use this chooser.",
                        ImGuiHoveredFlags_AllowWhenDisabled);
      ImGui::Separator();
      sectionItem("Animation / authored cameras", ControlsSection::Animation);
      sectionItem("Render setups", ControlsSection::RenderSetups);
      sectionItem("Physics", ControlsSection::Physics);
      sectionItem("Volumes / OpenVDB tools", ControlsSection::Volumes);
      ImGui::Separator();
      sectionItem("Rendering / display / overlays", ControlsSection::Rendering);
      sectionItem("Lights", ControlsSection::Lighting);
      sectionItem("Shadows", ControlsSection::Shadows);
      sectionItem("Volumetric Fog", ControlsSection::VolumetricFog);
      sectionItem("Global illumination (DDGI)", ControlsSection::Ddgi);
      sectionItem("Exposure / anti-aliasing / bloom", ControlsSection::PostProcess);
      sectionItem("Camera / scene transforms", ControlsSection::Transforms);
      ImGui::Separator();
      if (ImGui::MenuItem("BIM", nullptr, false, bimInspection.hasScene))
        requestedSection = ControlsSection::Bim;
      if (!bimInspection.hasScene)
        ShowItemTooltip("Load a BIM model to use its inspection tools.",
                        ImGuiHoveredFlags_AllowWhenDisabled);
      if (ImGui::MenuItem("Diagnostics / render passes"))
        openRendererDiagnostics(RendererDiagnosticsTab::Passes);
      if (ImGui::MenuItem("Renderer telemetry"))
        openRendererDiagnostics(RendererDiagnosticsTab::Timing);
      ImGui::EndMenu();
    }
    if (ImGui::SmallButton("Selection"))
      requestedSection = ControlsSection::Selection;
    ShowItemTooltip("Jump to the selected object's controls.");
    if (ImGui::SmallButton("Material"))
      requestedSection = ControlsSection::Material;
    ShowItemTooltip("Jump to resources, texture editing, material properties, Assign and Make unique.");
    ImGui::EndMenuBar();
  }
  const auto sectionAnchor = [&](ControlsSection section) {
    if (requestedSection != section) return false;
    // SetScrollFromPosY takes a window-relative screen position and adds the
    // current scroll itself. GetCursorPosY would count that scroll twice.
    ImGui::SetScrollFromPosY(ImGui::GetCursorScreenPos().y -
        ImGui::GetWindowPos().y - ImGui::GetStyle().WindowPadding.y, 0.0f);
    return true;
  };
  const auto historyButton = [&](const char* label, EditHistoryRequest request, bool enabled,
                                 const std::string& actionLabel) {
    ImGui::BeginDisabled(!enabled);
    if (ImGui::Button(label)) {
      requestEditorHistory(request);
      // Repeated clicks should continue to address the chosen document.
      if (editorHistory_.scope != EditorHistoryScope::Scene)
        ImGui::SetWindowFocus(historyScopeName(editorHistory_.scope));
    }
    historyButtonActive_ |= ImGui::IsItemActive();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) &&
        editorHistory_.scope == EditorHistoryScope::Scene && !actionLabel.empty())
      ImGui::SetTooltip("%s %s", request == EditHistoryRequest::Undo ? "Undo" : "Redo", actionLabel.c_str());
    ImGui::EndDisabled();
  };
  ImGui::TextDisabled("History · %s", historyScopeName(editorHistory_.scope));
  historyButton("Undo (Ctrl+Z)", EditHistoryRequest::Undo, editorHistory_.canUndo, undoEditLabel_);
  ImGui::SameLine();
  historyButton("Redo (Ctrl+Y)", EditHistoryRequest::Redo, editorHistory_.canRedo, redoEditLabel_);
  ImGui::Separator();
  sectionAnchor(ControlsSection::Project);
  if (ImGui::Combo("Import scale", &importScaleIndex_,
                   kImportScaleLabels.data(),
                   static_cast<int>(kImportScaleLabels.size()))) {
    importScaleIndex_ = std::clamp(
        importScaleIndex_, 0, static_cast<int>(kImportScaleValues.size()) - 1);
    importScale_ = kImportScaleValues[static_cast<size_t>(importScaleIndex_)];
    statusMessage_ = "Import scale set to " + ImportScaleLabel(importScale_) +
                     "; reload model to apply";
  }

  if (!sampleModelOptions_.empty()) {
    const bool hasSelection = selectedSampleModelIndex_ >= 0 &&
                              selectedSampleModelIndex_ <
                                  static_cast<int>(sampleModelOptions_.size());
    const char *preview =
        hasSelection
            ? sampleModelOptions_[selectedSampleModelIndex_].label.c_str()
            : "Select sample model";
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(0.0f, 0.0f),
        ImVec2(std::max(1.0f, viewport->WorkSize.x - 16.0f),
               std::max(1.0f, viewport->WorkSize.y - 16.0f)));
    if (ImGui::BeginCombo("Sample model", preview,
                          ImGuiComboFlags_HeightLargest)) {
      if (const auto choice = drawSampleModelList(
              sampleModelOptions_, sampleModelFilter_, selectedSampleModelIndex_)) {
        const auto &option = sampleModelOptions_[*choice];
        selectedSampleModelIndex_ = static_cast<int>(*choice);
        modelPathInput_ = option.path;
        queueModelLoadRequest(option.path, importScale_, option.label);
        statusMessage_ = "Model load requested: " + option.label + " @ " +
                         ImportScaleLabel(importScale_);
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndCombo();
    }
  } else {
    ImGui::TextDisabled("No sample models found");
  }

  ImGui::InputText("Model path", &modelPathInput_);

  if (ImGui::Button("Load model")) {
    selectedSampleModelIndex_ = sampleModelIndexForPath(modelPathInput_);
    queueModelLoadRequest(modelPathInput_, importScale_, modelPathInput_);
    statusMessage_ = "Model load requested: " + modelPathInput_ + " @ " +
                     ImportScaleLabel(importScale_);
  }

  ImGui::SameLine();

  if (ImGui::Button("Reload Default")) {
    modelPathInput_ = defaultModelPath_;
    selectedSampleModelIndex_ = sampleModelIndexForPath(modelPathInput_);
    queueModelLoadRequest(modelPathInput_, importScale_, "default model");
    statusMessage_ = "Model load requested: default model @ " +
                     ImportScaleLabel(importScale_);
  }

  ImGui::SameLine();
  if (ImGui::Button("Unload model")) {
    queueModelUnloadRequest();
    statusMessage_ = "Model unload requested";
  }

  if (ImGui::Button("Import / Merge glTF...") || openMerge) {
    mergeError_.clear();
    if (mergeModelPathInput_.empty() && isGltfMergePath(modelPathInput_)) {
      mergeModelPathInput_ = modelPathInput_;
      selectedMergeSampleIndex_ = sampleModelIndexForPath(mergeModelPathInput_);
    }
    ImGui::OpenPopup("Import glTF / GLB");
  }
  if (ImGui::IsPopupOpen("Import glTF / GLB"))
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(360.0f, limits.size.x), 0),
        ImVec2(limits.size.x, limits.size.y));
  if (ImGui::BeginPopupModal("Import glTF / GLB", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::TextWrapped("Adds a file to the current scene under a named parent.");
    if (ImGui::InputTextWithHint("File path", "Model.gltf or Model.glb", &mergeModelPathInput_))
      selectedMergeSampleIndex_ = sampleModelIndexForPath(mergeModelPathInput_);
    if (!sampleModelOptions_.empty()) {
      const bool selected = selectedMergeSampleIndex_ >= 0 &&
          size_t(selectedMergeSampleIndex_) < sampleModelOptions_.size();
      const auto* preview = selected ? sampleModelOptions_[size_t(selectedMergeSampleIndex_)].label.c_str()
                                     : "Choose a glTF / GLB sample";
      if (ImGui::BeginCombo("Sample file", preview)) {
        if (const auto choice = drawSampleModelList(sampleModelOptions_, mergeModelFilter_,
                selectedMergeSampleIndex_, true)) {
          selectedMergeSampleIndex_ = int(*choice);
          mergeModelPathInput_ = sampleModelOptions_[*choice].path;
          mergeError_.clear();
          ImGui::CloseCurrentPopup();
        }
        ImGui::EndCombo();
      }
    }
    ImGui::InputText("Parent name", &mergeParentNameInput_);
    ImGui::Checkbox("Use file's default scene", &mergeUseDefaultScene_);
    if (!mergeUseDefaultScene_) {
      ImGui::InputInt("Scene index", &mergeSceneIndex_);
      ImGui::TextDisabled("Scene numbers start at 0.");
    }
    if (!mergeError_.empty()) ImGui::TextWrapped("%s", mergeError_.c_str());
    if (ImGui::Button("Import")) {
      try {
        queueModelMergeRequest(mergeModelPathInput_, mergeParentNameInput_,
            mergeUseDefaultScene_ ? std::nullopt : std::optional<int>(mergeSceneIndex_));
        statusMessage_ = "Import requested: " + mergeModelPathInput_;
        mergeError_.clear();
        ImGui::CloseCurrentPopup();
      } catch (const std::exception& error) { mergeError_ = error.what(); }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }

  ImGui::InputText("Save path (.glb / .gltf)", &sceneSavePathInput_);
  ImGui::BeginDisabled(savedScenePath_.empty());
  if (ImGui::Button("Save scene")) sceneSaveRequest_ = savedScenePath_;
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(sceneSavePathInput_.empty());
  if (ImGui::Button("Save As")) sceneSaveRequest_ = sceneSavePathInput_;
  if (linkedSceneSaveAvailable_) {
    ImGui::SameLine();
    if (ImGui::Button("Save Linked As")) linkedSceneSaveRequest_ = sceneSavePathInput_;
  }
  ImGui::EndDisabled();
  if (linkedSceneSaveAvailable_)
    ImGui::TextWrapped("Save Linked As writes a companion .gltf beside the primary model. Save As makes a portable editable copy.");
  ImGui::TextWrapped("Exports all scenes in the primary asset. BIM/USD/VDB sidecars, physics setup and renderer settings use their own formats.");
  if (openImageExport) {
    ImGui::SetNextItemOpen(true);
    ImGui::SetScrollFromPosY(ImGui::GetCursorScreenPos().y -
        ImGui::GetWindowPos().y - ImGui::GetStyle().WindowPadding.y, 0.0f);
  }
  if (ImGui::TreeNode("Export Image")) {
    ImGui::TextUnformatted("Output path without extension");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (openImageExport) {
      ImGui::SetKeyboardFocusHere();
      ImGui::SetNavCursorVisible(true);
    }
    ImGui::InputText("##ImageExportPath", &imageExportPathInput_, ImGuiInputTextFlags_AutoSelectAll);
    const auto &style = ImGui::GetStyle();
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const auto sameLineIfFits = [&](const char *label) {
      const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
      if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
        ImGui::SameLine();
    };
    ImGui::BeginDisabled(imageExportPathInput_.empty());
    if (ImGui::Button("Scene EXR"))
      imageExportRequest_ = {imageExportPathInput_ + ".exr", false};
    sameLineIfFits("Viewport PNG");
    if (ImGui::Button("Viewport PNG"))
      imageExportRequest_ = {imageExportPathInput_ + "-viewport.png", true};
    sameLineIfFits("Window PNG");
    if (ImGui::Button("Window PNG"))
      imageExportRequest_ = {imageExportPathInput_ + "-window.png", false};
    ImGui::EndDisabled();
    if (imageExportPathInput_.empty()) ImGui::TextWrapped("Enter an output path to enable export.");
    ImGui::TreePop();
  }
  if (ImGui::Button("Reload Shaders (F5)"))
    shaderReloadRequested_ = true;
  ImGui::Checkbox("GPU hierarchy transforms", &gpuHierarchyTransforms_);
  if (ImGui::IsItemHovered())
    ImGui::SetTooltip("Optional compute propagation; keeps CPU state for editing, picking and physics.");
  sectionAnchor(ControlsSection::GltfScene);
  auto& xmp = *gltfXmpInspector_;
  xmp.setSource(gltfSource.model, sceneGraph.identity(), gltfSource.generation);
  xmp.drawAsset();
  drawGltfSceneSelector();
  xmp.drawScene(gltfSceneControls_.selected);
  if (sectionAnchor(ControlsSection::Animation)) ImGui::SetNextItemOpen(true);
  DrawGltfAnimationControls(gltfAnimationControls_);
  xmp.drawAnimation(gltfAnimationControls_.selectedClip);
  sectionAnchor(ControlsSection::Variants);
  drawMaterialVariantSelector();
  if (sectionAnchor(ControlsSection::RenderSetups)) ImGui::SetNextItemOpen(true);
  drawRenderSetupControls();

  if (ImGui::Button("Add Primitive")) {
    ImGui::OpenPopup("Add Primitive Menu");
  }
  if (ImGui::BeginPopup("Add Primitive Menu")) {
    if (ImGui::MenuItem("Quad")) {
      addScenePrimitive(ScenePrimitiveKind::Quad);
    }
    if (ImGui::MenuItem("Plane (double-sided wall)")) {
      addScenePrimitive(ScenePrimitiveKind::Plane);
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Cube")) {
      addScenePrimitive(ScenePrimitiveKind::Cube);
    }
    if (ImGui::MenuItem("Sphere")) {
      addScenePrimitive(ScenePrimitiveKind::Sphere);
    }
    if (ImGui::MenuItem("Triangular Prism")) {
      addScenePrimitive(ScenePrimitiveKind::TriangularPrism);
    }
    if (ImGui::MenuItem("Pyramid")) {
      addScenePrimitive(ScenePrimitiveKind::Pyramid);
    }
    if (ImGui::MenuItem("Torus")) {
      addScenePrimitive(ScenePrimitiveKind::Torus);
    }
    ImGui::EndPopup();
  }

  if (sectionAnchor(ControlsSection::Physics)) ImGui::SetNextItemOpen(true);
  drawPhysicsPanel(physicsPanelState_, physicsPanelOptions_);

  if (sectionAnchor(ControlsSection::Volumes)) ImGui::SetNextItemOpen(true);
  if (const auto output = openVdbAuthoring_->draw()) {
    modelPathInput_ = *output;
    importScale_ = 1.0f;
    importScaleIndex_ = 0;
    selectedSampleModelIndex_ = sampleModelIndexForPath(modelPathInput_);
    queueModelLoadRequest(modelPathInput_, 1.0f, modelPathInput_, openVdbAuthoring_->previewOptions());
    statusMessage_ = "OpenVDB preview load requested: " + modelPathInput_;
  }

  if (openVdbVolumeLoaded_ && ImGui::CollapsingHeader("OpenVDB volume")) {
    auto &volume = openVdbVolumeSettings_;
    ImGui::TextWrapped("%s", openVdbVolumeSource_.c_str());
    ImGui::Checkbox("Show volume", &volume.enabled);
    ImGui::Checkbox("Geometry shadows", &volume.receiveShadows);
    if (openVdbSequence_.available) {
      auto &sequence = openVdbSequence_;
      ImGui::Checkbox("Pause volume playback", &sequence.paused);
      ImGui::Checkbox("Loop volume playback", &sequence.loop);
      ImGui::DragFloat("Volume playback speed", &sequence.speed, 0.05f, 0.0f, 16.0f);
      int frame = static_cast<int>(sequence.frameIndex);
      if (ImGui::SliderInt("Volume frame", &frame, 0, static_cast<int>(sequence.frameCount) - 1,
                           "%d", ImGuiSliderFlags_AlwaysClamp))
        pendingOpenVdbSequenceSeek_ = static_cast<uint32_t>(frame);
      ImGui::Text("CPU volume frames: %.1f MiB", double(sequence.cachedBytes) / (1024.0 * 1024.0));
      if (sequence.asynchronous) {
        ImGui::TextUnformatted("Asynchronous sequence streaming");
        if (sequence.loading)
          ImGui::Text("%s frame %u; displaying frame %u", sequence.uploading ? "Uploading" : "Loading",
                      sequence.frameIndex, sequence.displayedFrameIndex);
      }
    }
    ImGui::DragFloat("Density", &volume.densityScale, 0.02f, 0.0f, 10000.0f);
    ImGui::ColorEdit3("Scattering tint", volume.scatteringColor.data());
    ImGui::SliderFloat("Anisotropy", &volume.anisotropy, -0.95f, 0.95f);
    ShowItemTooltip("Negative values favor back scattering; positive values favor forward scattering.");
    ImGui::SliderFloat("Multiple scattering", &volume.multipleScatteringStrength, 0.0f, 1.0f);
    ShowItemTooltip("Approximates repeated light scattering. Zero uses single scattering.");
    if (volume.multipleScatteringStrength > 0.0f) {
      int orders = static_cast<int>(volume.multipleScatteringOrders);
      if (ImGui::SliderInt("Additional scattering orders", &orders, 1, 4))
        volume.multipleScatteringOrders = static_cast<uint32_t>(orders);
    }
    ImGui::ColorEdit3("Emission color", volume.emissionColor.data(),
                      ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_Float);
    ImGui::DragFloat("Emission strength", &volume.emissionScale, 0.02f, 0.0f, 10000.0f);
    if (openVdbHasTemperature_) {
      ImGui::DragFloat("Temperature scale", &volume.temperatureScale, 1.0f, 0.0f, 100000.0f);
      ShowItemTooltip("Scales the selected temperature grid into Kelvin. Emission strength controls brightness.");
    }
    ImGui::SliderFloat("Ray step scale", &volume.stepScale, 0.25f, 4.0f);
    ShowItemTooltip("Smaller steps improve volume detail and increase rendering cost.");
  }

  ImGui::Separator();
  sectionAnchor(ControlsSection::Rendering);
  if (!renderEngineOptions_.empty()) {
    std::string renderEnginePreview{
        container::renderer::renderTechniqueDisplayName(activeRenderEngine_)};
    for (const RenderEngineOption &option : renderEngineOptions_) {
      if (option.id == activeRenderEngine_) {
        renderEnginePreview = option.label;
        break;
      }
    }
    if (ImGui::BeginCombo("Rendering Engine", renderEnginePreview.c_str())) {
      for (const RenderEngineOption &option : renderEngineOptions_) {
        const bool selected = option.id == activeRenderEngine_;
        ImGui::BeginDisabled(!option.available);
        if (ImGui::Selectable(option.label.c_str(), selected) &&
            option.available && !selected) {
          requestEngine(option);
        }
        ImGui::EndDisabled();
        if (!option.available) {
          ShowItemTooltip(option.unavailableReason,
                          ImGuiHoveredFlags_AllowWhenDisabled);
        } else if (option.id == container::renderer::RenderTechniqueId::RayTracing) {
          ShowItemTooltip("Progressive rendering with the native Vulkan ray-tracing pipeline "
                          "(VK_KHR_ray_tracing_pipeline). The first driver compile can take a few minutes.");
        } else if (option.id == container::renderer::RenderTechniqueId::PathTracing) {
          ShowItemTooltip("Progressive rendering with inline Vulkan ray queries (VK_KHR_ray_query).");
        }
        if (selected) {
          ImGui::SetItemDefaultFocus();
        }
      }
      ImGui::EndCombo();
    }
  }

  if (nativeRayPipelineCompiling_) {
    ImGui::TextUnformatted("Compiling Vulkan ray tracing pipeline");
    if (ImGui::SmallButton("Cancel switch"))
      pendingRenderEngineChange_ = activeRenderEngine_;
  }

  if (gaussianSplatsAvailable_ &&
      (activeRenderEngine_ == renderer::RenderTechniqueId::ForwardRaster ||
       activeRenderEngine_ == renderer::RenderTechniqueId::DeferredRaster)) {
    int filter = static_cast<int>(gaussianSplatFilter_);
    if (ImGui::Combo("Splat footprint filter", &filter, "Off\0Pixel footprint\0"))
      gaussianSplatFilter_ = static_cast<renderer::GaussianSplatFootprintFilter>(filter);
    ShowItemTooltip("Pixel footprint filtering reduces flicker in fine splat detail during camera motion.");
  }

  if (container::renderer::isReferenceRayTechnique(activeRenderEngine_)) {
    if (!referencePathStatus_.empty()) ImGui::TextWrapped("%s", referencePathStatus_.c_str());
    bool adaptiveBudget = ddgiSettings_.adaptiveSurfaceBudget;
    if (ImGui::Checkbox("Adaptive ray surface budget", &adaptiveBudget)) {
      auto candidate = ddgiSettings_;
      candidate.adaptiveSurfaceBudget = adaptiveBudget;
      trySetDdgiSettings(candidate);
    }
    ShowItemTooltip("Size new ray surface uploads from scene demand and available memory. Uses the GPU-sized startup cap if live heap budgets are unavailable.");
    constexpr uint64_t bytesPerMiB = 1024ull * 1024;
    ImS64 raySurfaceBudgetMiB = static_cast<ImS64>(ddgiSettings_.surfaceBudgetBytes / bytesPerMiB);
    if (ImGui::InputScalar("Ray surface budget (MiB)", ImGuiDataType_S64, &raySurfaceBudgetMiB,
                           nullptr, nullptr, nullptr,
                           ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll) &&
        raySurfaceBudgetMiB > 0 &&
        static_cast<uint64_t>(raySurfaceBudgetMiB) <= std::numeric_limits<uint64_t>::max() / bytesPerMiB) {
      auto candidate = ddgiSettings_;
      candidate.surfaceBudgetBytes = static_cast<uint64_t>(raySurfaceBudgetMiB) * bytesPerMiB;
      candidate.adaptiveSurfaceBudget = false;
      trySetDdgiSettings(candidate);
    }
    ShowItemTooltip("Press Enter to use a fixed cap shared by ray rendering and DDGI.");
    drawReferenceDisplaySelector("Reference display");
    if (activeRenderEngine_ == renderer::RenderTechniqueId::PathTracing) {
      int mode = static_cast<int>(referenceRestirMode_);
      if (ImGui::Combo("Direct light sampling", &mode,
                       "Reference\0ReSTIR candidates\0ReSTIR temporal\0ReSTIR spatiotemporal\0"))
        setReferenceRestirMode(static_cast<renderer::ReferenceRestirMode>(mode));
      ShowItemTooltip("Experimental resampling for local lights on opaque primary surfaces.");
    }
    if (ImGui::TreeNode("Reference camera lens")) {
      using Lens = container::renderer::ReferencePathLensSettings;
      auto lens = referencePathLens_;
      const bool apertureChanged = ImGui::DragFloat("Aperture radius", &lens.apertureRadius,
          0.005f, 0.0f, Lens::maxApertureRadius, "%.5g", ImGuiSliderFlags_AlwaysClamp);
      const bool focusChanged = ImGui::DragFloat("Focus distance", &lens.focusDistance,
          0.05f, Lens::minFocusDistance, Lens::maxFocusDistance, "%.5g", ImGuiSliderFlags_AlwaysClamp);
      if ((apertureChanged || focusChanged) && lens.valid()) referencePathLens_ = lens;
      if (ImGui::Button("Autofocus at viewport center")) referenceAutofocusRequested_ = true;
      ImGui::TextDisabled("Perspective cameras only. Zero radius uses the pinhole camera.");
      ImGui::TreePop();
    }
    auto fireflyClamp = referenceFireflyClamp_;
    if (ImGui::InputFloat("Firefly clamp", &fireflyClamp, 0.0f, 0.0f, "%.5g",
            ImGuiInputTextFlags_EnterReturnsTrue) && container::renderer::validReferenceFireflyClamp(fireflyClamp))
      referenceFireflyClamp_ = fireflyClamp;
    ShowItemTooltip("Limits the peak RGB value of each sample. Zero keeps the unclamped estimator.");
    if (ImGui::TreeNode("Reference display denoising")) {
      using Quality = container::renderer::ReferenceOidnQuality;
      using Dlss = container::renderer::UpscaleMode;
      using Settings = container::renderer::ReferenceOidnSettings;
      bool handoff = referenceOidn_.handoffSamples != 0;
      if (ImGui::Checkbox("Gradual denoiser handoff", &handoff)) {
        referenceOidn_.handoffSamples = handoff ? 64 : 0;
        if (handoff) {
          if (referenceOidn_.dlss == Dlss::Native) referenceOidn_.dlss = Dlss::Quality;
          if (referenceOidn_.quality == Quality::Off) referenceOidn_.optix = true;
        } else {
          referenceOidn_.dlss = Dlss::Native;
        }
      }
      if (handoff) {
        int spatial = referenceOidn_.optix ? 3 : static_cast<int>(referenceOidn_.quality) - 1;
        if (ImGui::Combo("Spatial denoiser", &spatial,
                "Vulkan OIDN Fast\0Vulkan OIDN Balanced\0Vulkan OIDN High\0OptiX guided HDR\0")) {
          referenceOidn_.optix = spatial == 3;
          referenceOidn_.quality = spatial == 3 ? Quality::Off : static_cast<Quality>(spatial + 1);
        }
        int reconstruction = static_cast<int>(referenceOidn_.dlss) - 1;
        if (ImGui::Combo("DLSS Ray Reconstruction", &reconstruction, "Quality\0Balanced\0Performance\0"))
          referenceOidn_.dlss = static_cast<Dlss>(reconstruction + 1);
        int samples = static_cast<int>(referenceOidn_.handoffSamples);
        if (ImGui::DragInt("Handoff target (spp)", &samples, 0.5f, 1, Settings::maxHandoffSamples,
                "%d", ImGuiSliderFlags_AlwaysClamp))
          referenceOidn_.handoffSamples = static_cast<uint32_t>(samples);
        ShowItemTooltip("Starts with DLSS Ray Reconstruction and blends toward the spatial result as samples accumulate.");
      } else {
        int backend = referenceOidn_.dlss != Dlss::Native ? 4 + static_cast<int>(referenceOidn_.dlss)
            : referenceOidn_.optix ? 4 : static_cast<int>(referenceOidn_.quality);
        if (ImGui::Combo("Display filter", &backend,
                "Off\0Vulkan OIDN Fast\0Vulkan OIDN Balanced\0Vulkan OIDN High\0OptiX guided HDR\0"
                "DLSS Ray Reconstruction Quality\0DLSS Ray Reconstruction Balanced\0DLSS Ray Reconstruction Performance\0")) {
          referenceOidn_.quality = backend < 4 ? static_cast<Quality>(backend) : Quality::Off;
          referenceOidn_.optix = backend == 4;
          referenceOidn_.dlss = backend > 4 ? static_cast<Dlss>(backend - 4) : Dlss::Native;
        }
      }
      int interval = static_cast<int>(referenceOidn_.sampleInterval);
      if ((referenceOidn_.optix || referenceOidn_.quality != Quality::Off) &&
          ImGui::SliderInt("Sample interval", &interval, 1, Settings::maxSampleInterval))
        referenceOidn_.sampleInterval = static_cast<uint32_t>(interval);
      ImGui::TextDisabled("EXR captures keep the raw accumulation.");
      ImGui::TreePop();
    }
    if (ImGui::TreeNode("Reference ground")) {
      using Ground = container::renderer::ReferenceGroundMode;
      auto ground = referenceGround_;
      int mode = static_cast<int>(ground.mode);
      bool changed = ImGui::Combo("Ground mode", &mode, "Off\0Surface\0Shadow matte\0");
      ground.mode = static_cast<Ground>(mode);
      if (ground.mode != Ground::Off)
        changed |= ImGui::DragFloat("Ground height (Y)", &ground.height, 0.05f);
      if (ground.mode == Ground::Surface) {
        changed |= ImGui::ColorEdit3("Ground base color (linear)", glm::value_ptr(ground.color));
        changed |= ImGui::SliderFloat("Ground metallic", &ground.metallic, 0.0f, 1.0f);
        changed |= ImGui::SliderFloat("Ground roughness", &ground.roughness, 0.0f, 1.0f);
      }
      if (ground.mode == Ground::ShadowMatte)
        ImGui::TextDisabled("Use EXR export for the linear shadow matte.");
      if (changed && ground.valid()) referenceGround_ = ground;
      ImGui::TreePop();
    }
  }

  drawRasterDisplaySelector("Display");
  if (ImGui::SmallButton("Open renderer diagnostics"))
    openRendererDiagnostics(RendererDiagnosticsTab::Viewport);
  static constexpr const char *kSceneViewportModeLabels[] = {"Editor",
                                                             "Render Preview"};
  int sceneViewportMode = static_cast<int>(sceneViewportMode_);
  if (ImGui::Combo("Viewport Mode", &sceneViewportMode,
                   kSceneViewportModeLabels,
                   IM_ARRAYSIZE(kSceneViewportModeLabels))) {
    sceneViewportMode_ = static_cast<SceneViewportMode>(sceneViewportMode);
  }
  std::vector<std::string> msaaLabels;
  std::vector<const char *> msaaLabelPtrs;
  msaaLabels.reserve(msaaSampleOptions_.size());
  msaaLabelPtrs.reserve(msaaSampleOptions_.size());
  int msaaIndex = 0;
  for (size_t i = 0; i < msaaSampleOptions_.size(); ++i) {
    if (msaaSampleOptions_[i] == msaaSamples_) {
      msaaIndex = static_cast<int>(i);
    }
    msaaLabels.push_back(std::to_string(msaaSampleOptions_[i]) + "x");
  }
  for (const std::string &label : msaaLabels) {
    msaaLabelPtrs.push_back(label.c_str());
  }
  if (!msaaLabelPtrs.empty() &&
      ImGui::Combo("MSAA", &msaaIndex, msaaLabelPtrs.data(),
                   static_cast<int>(msaaLabelPtrs.size()))) {
    const uint32_t requestedSamples =
        msaaSampleOptions_[static_cast<size_t>(msaaIndex)];
    if (requestedSamples != msaaSamples_) {
      pendingMsaaSamples_ = requestedSamples;
      statusMessage_ = "MSAA change pending: " +
                       std::to_string(requestedSamples) + "x";
    }
  }

  ImGui::BeginDisabled(!editorOverlaysEnabled());
  ImGui::Checkbox("Overlay vertices", &showGeometryOverlay_);
  ImGui::Checkbox("Overlay lights", &showLightGizmos_);
  ImGui::Checkbox("Normal validation", &normalValidationSettings_.enabled);
  if (normalValidationSettings_.enabled) {
    ImGui::Checkbox("Normal validation face fill",
                    &normalValidationSettings_.showFaceFill);
    ImGui::SliderFloat("Normal line length",
                       &normalValidationSettings_.lineLength, 0.01f, 100.0f);
    ImGui::SliderFloat("Normal line offset",
                       &normalValidationSettings_.lineOffset, 0.0f, 0.05f);
    ImGui::SliderFloat("Normal face alpha",
                       &normalValidationSettings_.faceAlpha, 0.0f, 1.0f);
    if (wireframeWideLineSupported_) {
      ImGui::SliderFloat("Normal line width",
                         &normalValidationSettings_.lineWidth, 1.0f, 100.0f);
    } else {
      normalValidationSettings_.lineWidth = 1.0f;
      ImGui::BeginDisabled();
      ImGui::SliderFloat("Normal line width",
                         &normalValidationSettings_.lineWidth, 1.0f, 1.0f);
      ImGui::EndDisabled();
    }
  }

  ImGui::Separator();
  ImGui::Text("Wireframe Debug");
  ImGui::TextDisabled("Backend: %s", wireframeRasterModeSupported_
                                         ? "Native raster line"
                                         : "Shader fallback");
  if (!wireframeSupported_) {
    ImGui::BeginDisabled();
  }
  ImGui::Checkbox("Wireframe Enabled", &wireframeSettings_.enabled);
  int wireframeMode = static_cast<int>(wireframeSettings_.mode);
  static constexpr const char *kWireframeModeLabels[] = {"Overlay", "Full"};
  if (ImGui::Combo("Wireframe Mode", &wireframeMode, kWireframeModeLabels,
                   IM_ARRAYSIZE(kWireframeModeLabels))) {
    wireframeSettings_.mode = static_cast<WireframeMode>(wireframeMode);
  }
  ImGui::Checkbox("Wireframe Depth Test", &wireframeSettings_.depthTest);
  ImGui::ColorEdit3("Wireframe Color", &wireframeSettings_.color.x);
  ImGui::SliderFloat("Wireframe Intensity",
                     &wireframeSettings_.overlayIntensity, 0.0f, 1.0f);
  if (wireframeWideLineSupported_) {
    ImGui::SliderFloat("Wireframe Line Width", &wireframeSettings_.lineWidth,
                       1.0f, 8.0f);
  } else {
    wireframeSettings_.lineWidth = 1.0f;
    ImGui::BeginDisabled();
    ImGui::SliderFloat("Wireframe Line Width", &wireframeSettings_.lineWidth,
                       1.0f, 1.0f);
    ImGui::EndDisabled();
  }
  if (!wireframeSupported_) {
    wireframeSettings_.enabled = false;
    ImGui::EndDisabled();
    ImGui::TextDisabled("Wireframe unavailable: fillModeNonSolid unsupported");
  }
  ImGui::EndDisabled();
  ImGui::Text("Scene nodes: %zu", sceneGraph.nodeCount());
  ImGui::Text("Renderable primitives: %zu",
              sceneGraph.renderableNodes().size());

  const bool openHierarchy = sectionAnchor(ControlsSection::Hierarchy);
  if (openHierarchy && sceneGraph.nodeCount() != 0)
    ImGui::SetNextItemOpen(true);
  drawSceneHierarchy(sceneGraph, rootSceneNode, selectedMeshNode, selectMeshNode,
                     focusSceneNode, setSceneNodeVisible, reparentSceneNode,
                     setSceneNodeSelectable, setSceneNodeHoverable,
                     setSceneIsolation);
  drawBimSpatialHierarchy(bimInspection, openHierarchy);

  if (!bimInspection.hasScene) {
    bimMeasurementModelPath_.clear();
    bimMeasurementEffectiveImportScale_ = 1.0f;
    bimMeasurementObjectCount_ = 0u;
    bimMeasurementPointA_ = {};
    bimMeasurementPointB_ = {};
    bimMeasurementPointC_ = {};
    bimMeasurementAnnotations_.clear();
    nextBimMeasurementAnnotationId_ = 1u;
    selectedBimMeasurementAnnotationIndex_ = -1;
    selectedBimStoreyRangeIndex_ = -1;
    if (!bimInspection.federated) resetSelectionSets();
  } else {
    const float effectiveScale =
        bimInspection.hasEffectiveImportScale
            ? bimInspection.effectiveImportScale
            : (bimInspection.hasImportScale ? bimInspection.importScale : 1.0f);
    const bool measurementSourceChanged =
        bimMeasurementModelPath_ != bimInspection.modelPath ||
        std::abs(bimMeasurementEffectiveImportScale_ - effectiveScale) >
            0.000001f ||
        bimMeasurementObjectCount_ != bimInspection.objectCount;
    if (measurementSourceChanged) {
      bimMeasurementModelPath_ = bimInspection.modelPath;
      bimMeasurementEffectiveImportScale_ = effectiveScale;
      bimMeasurementObjectCount_ = bimInspection.objectCount;
      bimMeasurementPointA_ = {};
      bimMeasurementPointB_ = {};
      bimMeasurementPointC_ = {};
      bimMeasurementAnnotations_.clear();
      nextBimMeasurementAnnotationId_ = 1u;
      selectedBimMeasurementAnnotationIndex_ = -1;
      selectedBimStoreyRangeIndex_ = -1;
      if (!bimInspection.federated) resetSelectionSets();
    }
  }

  if (bimInspection.hasScene) {
    ImGui::Separator();
    const bool focusBimSearch = requestedSection == ControlsSection::BimFind;
    const bool focusBimProperties = requestedSection == ControlsSection::BimProperties;
    const bool focusBimViewpoints = requestedSection == ControlsSection::BimViewpoints;
    if (sectionAnchor(ControlsSection::Bim) || focusBimSearch || focusBimProperties || focusBimViewpoints)
      ImGui::SetNextItemOpen(true);
    if (ImGui::TreeNode("BIM")) {
      if (ImGui::SmallButton("IFC Sources...")) openIfcSources();
      drawBimElementBrowser(bimInspection, focusBimSearch);
      ImGui::Text("Objects: %zu", bimInspection.objectCount);
      ImGui::Text("Objects by geometry: %zu mesh, %zu point-cloud, %zu curve",
                  bimInspection.meshObjectCount, bimInspection.pointObjectCount,
                  bimInspection.curveObjectCount);
      ImGui::Text("Mesh draws: %zu opaque, %zu transparent",
                  bimInspection.opaqueDrawCount,
                  bimInspection.transparentDrawCount);
      ImGui::Text("Point-cloud draws: %zu opaque, %zu transparent",
                  bimInspection.pointOpaqueDrawCount,
                  bimInspection.pointTransparentDrawCount);
      ImGui::Text("Curve draws: %zu opaque, %zu transparent",
                  bimInspection.curveOpaqueDrawCount,
                  bimInspection.curveTransparentDrawCount);
      ImGui::Text("Native point draws: %zu opaque, %zu transparent",
                  bimInspection.nativePointOpaqueDrawCount,
                  bimInspection.nativePointTransparentDrawCount);
      ImGui::Text("Native curve draws: %zu opaque, %zu transparent",
                  bimInspection.nativeCurveOpaqueDrawCount,
                  bimInspection.nativeCurveTransparentDrawCount);
      ImGui::Text("Meshlet clusters: %zu (%zu source, %zu estimated)",
                  bimInspection.meshletClusterCount,
                  bimInspection.meshletSourceClusterCount,
                  bimInspection.meshletEstimatedClusterCount);
      ImGui::Text("Cluster references: %zu object refs, max LOD %u",
                  bimInspection.meshletObjectReferenceCount,
                  bimInspection.meshletMaxLodLevel);
      ImGui::Text("GPU meshlet residency: %zu objects, %zu clusters, %.2f MB, "
                  "compute %s%s",
                  bimInspection.meshletGpuResidentObjectCount,
                  bimInspection.meshletGpuResidentClusterCount,
                  static_cast<double>(bimInspection.meshletGpuBufferBytes) /
                      (1024.0 * 1024.0),
                  bimInspection.meshletGpuComputeReady ? "ready" : "offline",
                  bimInspection.meshletGpuDispatchPending ? ", pending" : "");
      ImGui::Text("Optimized metadata cacheable: %s",
                  bimInspection.optimizedModelMetadataCacheable ? "yes" : "no");
      ImGui::Text("Optimized metadata cache: %s",
                  !bimInspection.optimizedModelMetadataCacheStatus.empty()
                      ? bimInspection.optimizedModelMetadataCacheStatus.c_str()
                  : bimInspection.optimizedModelMetadataCacheHit ? "hit"
                  : bimInspection.optimizedModelMetadataCacheWritten
                      ? "written"
                      : "not written");
      ImGui::Text("Floor-plan overlays: %zu", bimInspection.floorPlanDrawCount);
      ImGui::Text("Types: %zu", bimInspection.uniqueTypeCount);
      ImGui::Text("Storeys: %zu", bimInspection.uniqueStoreyCount);
      ImGui::Text("Materials: %zu", bimInspection.uniqueMaterialCount);
      ImGui::Text("Disciplines: %zu", bimInspection.uniqueDisciplineCount);
      ImGui::Text("Phases: %zu", bimInspection.uniquePhaseCount);
      ImGui::Text("Fire ratings: %zu", bimInspection.uniqueFireRatingCount);
      ImGui::Text("Load-bearing values: %zu",
                  bimInspection.uniqueLoadBearingCount);
      ImGui::Text("Statuses: %zu", bimInspection.uniqueStatusCount);
      if (!bimInspection.modelPath.empty()) {
        TextWrappedPathValue("Source", bimInspection.modelPath);
      }
      if (const auto *report = bimInspection.importReport;
          report && report->completeness !=
                        container::geometry::ImportCompleteness::Unreported) {
        const bool complete = report->completeness ==
                              container::geometry::ImportCompleteness::Complete;
        if (!complete)
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.7f, 0.25f, 1.0f));
        ImGui::TextWrapped("%s", report->summary().c_str());
        if (!complete)
          ImGui::PopStyleColor();
        if (!report->diagnostics.empty() &&
            ImGui::TreeNode("Import warnings")) {
          for (const auto &[type, count] : report->representationWarnings)
            ImGui::Text("%s: %zu product/representation pairs", type.c_str(),
                        count);
          if (ImGui::BeginChild("Import warning details", ImVec2(0, 200),
                                ImGuiChildFlags_Borders,
                                ImGuiWindowFlags_HorizontalScrollbar)) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(report->diagnostics.size()));
            while (clipper.Step()) {
              for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const auto &d = report->diagnostics[static_cast<size_t>(i)];
                ImGui::Text("%s #%u / product #%u (%s): %s",
                            d.representationType.c_str(), d.entityId,
                            d.productId, d.productGuid.c_str(),
                            d.reason.c_str());
              }
            }
          }
          ImGui::EndChild();
          ImGui::TreePop();
        }
      }
      if (bimInspection.hasSourceUnits) {
        ImGui::TextWrapped("Source units: %s",
                           bimInspection.sourceUnits.c_str());
      }
      if (bimInspection.hasMetersPerUnit) {
        ImGui::Text("Meters per unit: %.9g", bimInspection.metersPerUnit);
      }
      if (bimInspection.hasImportScale) {
        ImGui::Text("Import scale: %.9g", bimInspection.importScale);
      }
      if (bimInspection.hasEffectiveImportScale) {
        ImGui::Text("Effective import scale: %.9g",
                    bimInspection.effectiveImportScale);
      }
      if (bimInspection.hasSourceUpAxis) {
        ImGui::TextWrapped("Source up axis: %s",
                           bimInspection.sourceUpAxis.c_str());
      }
      if (bimInspection.hasCoordinateOffset) {
        ImGui::Text("Coordinate offset: %.3f, %.3f, %.3f",
                    bimInspection.coordinateOffset.x,
                    bimInspection.coordinateOffset.y,
                    bimInspection.coordinateOffset.z);
        if (!bimInspection.coordinateOffsetSource.empty()) {
          ImGui::TextWrapped("Offset source: %s",
                             bimInspection.coordinateOffsetSource.c_str());
        }
      }
      if (!bimInspection.crsName.empty() ||
          !bimInspection.crsAuthority.empty() ||
          !bimInspection.crsCode.empty()) {
        std::string crs = bimInspection.crsName;
        if (!bimInspection.crsAuthority.empty() ||
            !bimInspection.crsCode.empty()) {
          if (!crs.empty()) {
            crs += " ";
          }
          crs += "(" + bimInspection.crsAuthority;
          if (!bimInspection.crsAuthority.empty() &&
              !bimInspection.crsCode.empty()) {
            crs += ":";
          }
          crs += bimInspection.crsCode + ")";
        }
        ImGui::TextWrapped("CRS: %s", crs.c_str());
      }
      if (!bimInspection.mapConversionName.empty()) {
        ImGui::TextWrapped("Map conversion: %s",
                           bimInspection.mapConversionName.c_str());
      }
      if (ImGui::TreeNode("Georeference and Units")) {
        auto drawMetadataRow = [](const char *label, const std::string &value) {
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          ImGui::TextDisabled("%s", label);
          ImGui::TableNextColumn();
          if (value.empty()) {
            ImGui::TextDisabled("not exposed");
          } else {
            TextWrappedPathValue("", value);
          }
        };
        auto drawMetadataFloatRow = [](const char *label, bool present,
                                       float value, const char *format) {
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          ImGui::TextDisabled("%s", label);
          ImGui::TableNextColumn();
          if (present) {
            ImGui::Text(format, value);
          } else {
            ImGui::TextDisabled("not exposed");
          }
        };
        if (ImGui::BeginTable("BimGeoreferenceAndUnits", 2,
                              ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingStretchProp)) {
          drawMetadataRow("Source path", bimInspection.modelPath);
          drawMetadataRow("Source units", bimInspection.sourceUnits);
          drawMetadataFloatRow("Meters per unit",
                               bimInspection.hasMetersPerUnit,
                               bimInspection.metersPerUnit, "%.9g");
          drawMetadataFloatRow("Import scale", bimInspection.hasImportScale,
                               bimInspection.importScale, "%.9g");
          drawMetadataFloatRow("Effective import scale",
                               bimInspection.hasEffectiveImportScale,
                               bimInspection.effectiveImportScale, "%.9g");
          drawMetadataRow("Source up axis", bimInspection.sourceUpAxis);
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          ImGui::TextDisabled("Coordinate offset");
          ImGui::TableNextColumn();
          if (bimInspection.hasCoordinateOffset) {
            ImGui::Text("%.3f, %.3f, %.3f", bimInspection.coordinateOffset.x,
                        bimInspection.coordinateOffset.y,
                        bimInspection.coordinateOffset.z);
          } else {
            ImGui::TextDisabled("not exposed");
          }
          drawMetadataRow("Offset source",
                          bimInspection.coordinateOffsetSource);
          drawMetadataRow("CRS name", bimInspection.crsName);
          drawMetadataRow("CRS authority", bimInspection.crsAuthority);
          drawMetadataRow("CRS code", bimInspection.crsCode);
          drawMetadataRow("Map conversion", bimInspection.mapConversionName);
          ImGui::EndTable();
        }
        if (bimInspection.crsName.empty() &&
            bimInspection.crsAuthority.empty() &&
            bimInspection.crsCode.empty()) {
          ImGui::TextDisabled("No CRS metadata exposed");
        }
        if (bimInspection.hasSelectedCoordinateReadout) {
          ImGui::Separator();
          ImGui::TextDisabled("Selected coordinate readout");
          DrawBimCoordinateReadout(bimInspection.selectedCoordinateReadout);
        }
        if (bimInspection.hasOriginRebaseRecommendation) {
          const auto &recommendation =
              bimInspection.originRebaseRecommendation;
          ImGui::Separator();
          ImGui::Text(
              "Origin rebase recommended: %s",
              recommendation.recommended ? "yes" : "no");
          ImGui::Text("Largest project coordinate: %.3f",
                      recommendation.largestProjectCoordinateMagnitude);
          ImGui::Text("Survey offset magnitude: %.3f",
                      recommendation.surveyOffsetMagnitude);
        }
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("Schedules and Quantities")) {
        if (ImGui::Button("Open IFC quantity takeoff")) openBimTakeoff();
        ImGui::TextWrapped("Schedules below count drawable rows and estimate area and volume from bounding boxes in renderer units (u).");
        ImGui::Text("By IFC class and storey");
        DrawBimScheduleRows("BimScheduleClassStoreyRows",
                            bimInspection.scheduleByClassAndStoreyRows);
        ImGui::Separator();
        ImGui::Text("By type and storey");
        DrawBimScheduleRows("BimScheduleTypeStoreyRows",
                            bimInspection.scheduleByTypeAndStoreyRows);
        ImGui::Separator();
        ImGui::Text("Material totals");
        DrawBimScheduleRows("BimScheduleMaterialTotals",
                            bimInspection.scheduleByMaterialRows);
        ImGui::TreePop();
      }

      drawBimRevisionComparePanel();
      drawBimIdsValidationPanel();

      const std::string semanticColorLabel(
          container::renderer::bimSemanticColorModeLabel(
              bimSemanticColorMode_));
      if (ImGui::BeginCombo("Semantic color", semanticColorLabel.c_str())) {
        for (container::renderer::BimSemanticColorMode mode :
             container::renderer::kBimSemanticColorModes) {
          const std::string label(
              container::renderer::bimSemanticColorModeLabel(mode));
          const bool selected = bimSemanticColorMode_ == mode;
          if (ImGui::Selectable(label.c_str(), selected)) {
            bimSemanticColorMode_ = mode;
          }
          if (selected) {
            ImGui::SetItemDefaultFocus();
          }
        }
        ImGui::EndCombo();
      }
      if (ImGui::TreeNode("Semantic color legend")) {
        if (bimSemanticColorMode_ ==
            container::renderer::BimSemanticColorMode::Off) {
          ImGui::TextDisabled(
              "Original materials do not have a generated semantic legend");
          if (bimInspection.hasSelection) {
            glm::vec4 color = bimInspection.sourceColor;
            ImGui::BeginDisabled();
            ImGui::ColorEdit4("Selected source color", &color.x);
            ImGui::EndDisabled();
          }
        } else {
          const std::span<const std::string> legendValues =
              BimSemanticLegendValues(bimSemanticColorMode_, bimInspection);
          if (bimInspection.hasSelection) {
            const std::string selectedSemanticValue =
                BimSemanticSelectionValue(bimSemanticColorMode_, bimInspection);
            ImGui::TextWrapped("Selected semantic value: %s",
                               selectedSemanticValue.empty()
                                   ? "not assigned"
                                   : selectedSemanticValue.c_str());
            if (const auto selectedLegendIndex =
                    FindStringIndex(legendValues, selectedSemanticValue)) {
              ImGui::ColorButton("Selected semantic color",
                                 BimSemanticLegendColor(bimSemanticColorMode_,
                                                        *selectedLegendIndex),
                                 ImGuiColorEditFlags_NoTooltip |
                                     ImGuiColorEditFlags_NoDragDrop,
                                 ImVec2(18.0f, 18.0f));
              ImGui::SameLine();
              ImGui::Text("Semantic ID: %u",
                          static_cast<uint32_t>(*selectedLegendIndex + 1u));
            } else if (!selectedSemanticValue.empty()) {
              ImGui::TextDisabled(
                  "Selected value is not in the exposed legend");
            }
          }
          if (legendValues.empty()) {
            ImGui::TextDisabled("No legend values exposed for this mode");
          } else {
            ImGui::TextDisabled("Palette matches the active BIM semantic mode");
            if (ImGui::BeginChild("BimSemanticLegend", ImVec2(0.0f, 220.0f))) {
              for (size_t i = 0; i < legendValues.size(); ++i)
                DrawSemanticLegendEntry(bimSemanticColorMode_, i, legendValues[i]);
            }
            ImGui::EndChild();
          }
        }
        ImGui::TreePop();
      }

      auto drawStringFilterCombo = [](const char *label, const char *allLabel,
                                      std::span<const std::string> values,
                                      bool &filterEnabled,
                                      std::string &filterValue) {
        if (values.empty()) {
          filterEnabled = false;
          filterValue.clear();
          return;
        }
        std::string currentLabel =
            filterEnabled && !filterValue.empty() ? filterValue : allLabel;
        const bool currentKnown =
            !filterEnabled || std::ranges::contains(values, filterValue);
        if (!currentKnown) {
          currentLabel = allLabel;
          filterEnabled = false;
          filterValue.clear();
        }
        if (ImGui::BeginCombo(label, currentLabel.c_str())) {
          const bool allSelected = !filterEnabled;
          if (ImGui::Selectable(allLabel, allSelected)) {
            filterEnabled = false;
            filterValue.clear();
          }
          if (allSelected) {
            ImGui::SetItemDefaultFocus();
          }
          for (const std::string &value : values) {
            const bool selected = filterEnabled && filterValue == value;
            if (ImGui::Selectable(value.c_str(), selected)) {
              filterEnabled = true;
              filterValue = value;
            }
            if (selected) {
              ImGui::SetItemDefaultFocus();
            }
          }
          ImGui::EndCombo();
        }
      };

      const auto storeyRanges = bimInspection.elementStoreyRanges;
      const auto bimStoreyDisplayName = [&](std::string_view name, std::string_view id) {
        if (id.empty()) return std::string(name);
        if (name.empty()) name = "Storey";
        const auto identity = container::geometry::ifc::SplitIfcFederationSourceId(id);
        if (!identity) return std::format("{} ({})", name, id);
        const auto source = ifcSourceLabel(id);
        if (std::ranges::count(ifcSourcesUiState_.rows, source, &IfcSourcesUiRow::name) > 1)
          return std::format("{} ({} [{}] / {})", name, source, identity->sourceKey, identity->rawSourceId);
        return std::format("{} ({} / {})", name, source, identity->rawSourceId);
      };
      const auto bimStoreyRangeLabel = [&](const renderer::BimStoreyRange &range) {
        return std::format("{} ({:.2f}..{:.2f})",
                           bimStoreyDisplayName(range.label, range.storeyId),
                           range.minElevation, range.maxElevation);
      };
      const auto findStoreyRange = [&](std::string_view name, std::string_view id) {
        return std::ranges::find_if(storeyRanges, [&](const auto &range) {
          return range.storeyId == id && (!id.empty() || range.label == name);
        });
      };
      const auto clearStoreyFilter = [&] {
        bimFilterState_.storeyFilterEnabled = false;
        bimFilterState_.storey.clear();
        bimFilterState_.storeyId.clear();
      };
      const auto selectStoreyFilter = [&](std::string_view name, std::string_view id = {}) {
        bimFilterState_.storeyFilterEnabled = true;
        bimFilterState_.storey = name;
        bimFilterState_.storeyId = id;
        if (selectedBimStoreyRangeIndex_ >= 0 &&
            static_cast<size_t>(selectedBimStoreyRangeIndex_) < storeyRanges.size()) {
          const auto &planned = storeyRanges[selectedBimStoreyRangeIndex_];
          if (planned.storeyId != id || (id.empty() && planned.label != name))
            selectedBimStoreyRangeIndex_ = -1;
        }
      };
      const auto selectedStoreyName = !bimInspection.storeyName.empty()
          ? std::string_view(bimInspection.storeyName) : std::string_view(bimInspection.storeyId);
      const auto selectedStoreyId = [&]() -> std::string_view {
        if (bimInspection.storeyId.empty() ||
            findStoreyRange(selectedStoreyName, bimInspection.storeyId) == storeyRanges.end())
          return {};
        return bimInspection.storeyId;
      };
      const auto storeyFilterMatches = [&](std::string_view name, std::string_view id = {}) {
        return bimFilterState_.storeyFilterEnabled && bimFilterState_.storeyId == id &&
               (!id.empty() || bimFilterState_.storey == name);
      };
      const auto applyStoreyFilter = [&](const renderer::BimStoreyRange &range) {
        selectStoreyFilter(range.label, range.storeyId);
      };
      auto applyStoreyPlanSlice =
          [&](const container::renderer::BimStoreyRange &storeyRange,
              bool enableFloorPlanOverlay) {
            const float height =
                storeyRange.maxElevation - storeyRange.minElevation;
            const float margin = std::max(0.05f, height * 0.03f);
            applyStoreyFilter(storeyRange);
            sectionPlaneState_.enabled = true;
            sectionPlaneAxis_ = 1;
            sectionPlaneState_.normal = {0.0f, -1.0f, 0.0f};
            sectionPlaneState_.offset = -(storeyRange.maxElevation + margin);
            if (enableFloorPlanOverlay) {
              bimFloorPlanOverlayState_.enabled = true;
              bimFloorPlanOverlayState_.elevationMode =
                  BimFloorPlanElevationMode::SourceElevation;
            }
          };
      auto clearStoreyPlanPreset = [&]() {
        clearStoreyFilter();
        sectionPlaneState_ = {};
        sectionPlaneAxis_ = 1;
        selectedBimStoreyRangeIndex_ = -1;
      };
      auto floorSliceMatchesStorey =
          [&](const container::renderer::BimStoreyRange &storeyRange) {
            return sectionPlaneState_.enabled && sectionPlaneAxis_ == 1 &&
                   sectionPlaneState_.normal.y < 0.0f &&
                   storeyFilterMatches(storeyRange.label, storeyRange.storeyId);
          };

      const auto requestElevationView = [&](CameraViewPreset preset) {
        bimElevationViewState_.preset = preset;
        bimElevationViewRequest_ = BimElevationViewRequest{
            .preset = preset,
            .style = bimElevationViewState_.style,
            .forceOrthographic = bimElevationViewState_.forceOrthographic,
            .useDepthTestedLines = bimElevationViewState_.useDepthTestedLines,
            .syncSectionPlaneToView =
                bimElevationViewState_.syncSectionPlaneToView};
      };

      if (ImGui::TreeNode("BIM Elevation View")) {
        static constexpr const char *kElevationViewLabels[] = {
            "Front elevation", "Back elevation", "Right elevation",
            "Left elevation"};
        int elevationPresetIndex = 0;
        switch (bimElevationViewState_.preset) {
        case CameraViewPreset::Back:
          elevationPresetIndex = 1;
          break;
        case CameraViewPreset::Right:
          elevationPresetIndex = 2;
          break;
        case CameraViewPreset::Left:
          elevationPresetIndex = 3;
          break;
        default:
          elevationPresetIndex = 0;
          break;
        }
        if (ImGui::Combo("Elevation view", &elevationPresetIndex,
                         kElevationViewLabels,
                         IM_ARRAYSIZE(kElevationViewLabels))) {
          static constexpr std::array kElevationPresets{
              CameraViewPreset::Front, CameraViewPreset::Back,
              CameraViewPreset::Right, CameraViewPreset::Left};
          bimElevationViewState_.preset = kElevationPresets[static_cast<size_t>(
              std::clamp(elevationPresetIndex, 0, 3))];
        }
        int elevationStyle = static_cast<int>(bimElevationViewState_.style);
        static constexpr const char *kElevationStyleLabels[] = {
            "Shaded", "Technical", "Hidden line"};
        if (ImGui::Combo("Technical style", &elevationStyle,
                         kElevationStyleLabels,
                         IM_ARRAYSIZE(kElevationStyleLabels))) {
          bimElevationViewState_.style =
              static_cast<BimElevationTechnicalStyle>(
                  std::clamp(elevationStyle, 0, 2));
        }
        ImGui::Checkbox("Force orthographic",
                        &bimElevationViewState_.forceOrthographic);
        if (bimElevationViewState_.style ==
            BimElevationTechnicalStyle::ShadedWithLines) {
          ImGui::Checkbox("Depth-tested lines",
                          &bimElevationViewState_.useDepthTestedLines);
        }
        ImGui::Checkbox("Align section plane to elevation",
                        &bimElevationViewState_.syncSectionPlaneToView);
        if (ImGui::Button("Apply elevation view")) {
          requestElevationView(bimElevationViewState_.preset);
        }
        if (ImGui::BeginTable("BimElevationQuickViews", 2,
                              ImGuiTableFlags_SizingStretchSame)) {
          ImGui::TableNextColumn();
          if (ImGui::SmallButton("Front elevation")) {
            requestElevationView(CameraViewPreset::Front);
          }
          ImGui::TableNextColumn();
          if (ImGui::SmallButton("Back elevation")) {
            requestElevationView(CameraViewPreset::Back);
          }
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          if (ImGui::SmallButton("Right elevation")) {
            requestElevationView(CameraViewPreset::Right);
          }
          ImGui::TableNextColumn();
          if (ImGui::SmallButton("Left elevation")) {
            requestElevationView(CameraViewPreset::Left);
          }
          ImGui::EndTable();
        }
        ImGui::Text("Active style: %s",
                    BimElevationTechnicalStyleLabel(appliedBimElevationStyle_));
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("BIM Drawing Export")) {
        using Mode = container::renderer::BimDrawingExportMode;
        auto &drawing = bimDrawingExportUiState_;
        int mode = static_cast<int>(drawing.mode);
        if (ImGui::Combo("Drawing view", &mode, "Plan\0Elevation\0Active section\0")) {
          drawing.mode = static_cast<Mode>(mode);
        }
        ImGui::InputText("SVG path", &drawing.path);
        ImGui::InputFloat("Paper width (mm)", &drawing.paperWidthMm, 1.0f,
                          10.0f, "%.1f");
        ImGui::InputFloat("Paper height (mm)", &drawing.paperHeightMm, 1.0f,
                          10.0f, "%.1f");
        if (drawing.mode == Mode::Plan) {
          ImGui::Checkbox("Use print scale for plan", &drawing.usePrintScaleForPlan);
        } else {
          ImGui::TextDisabled("Uses the active orthographic view.");
        }
        if (drawing.mode == Mode::Plan && !drawing.usePrintScaleForPlan) {
          ImGui::InputFloat("Model units / paper mm", &drawing.modelUnitsPerPaperMm,
                            1.0f, 10.0f, "%.2f");
        } else {
          ImGui::InputFloat("Print scale (1:N)", &drawing.scaleDenominator,
                            1.0f, 10.0f, "%.2f");
        }
        const bool canExport = !drawing.path.empty();
        if (!canExport) {
          ImGui::BeginDisabled();
        }
        if (ImGui::Button("Export SVG")) {
          drawing.exportRequested = true;
          statusMessage_ = "BIM drawing SVG export requested";
        }
        if (!canExport) {
          ImGui::EndDisabled();
        }
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("Search and Filters")) {
        ImGui::InputText("Search filter values", &bimQuickFilterSearch_);
        if (ImGui::SmallButton("Clear search")) {
          bimQuickFilterSearch_.clear();
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear all BIM filters")) {
          clearBcfVisibilityRequested_ = true;
          bimFilterState_ = {};
          bimPhaseTimelineUiState_ = {};
          selectedBimStoreyRangeIndex_ = -1;
          statusMessage_ = "Cleared BIM filters";
        }
        ImGui::TextWrapped(
            "Active filters: %s%s%s%s%s%s%s%s%s%s%s",
            bimFilterState_.typeFilterEnabled ? "type " : "",
            bimFilterState_.storeyFilterEnabled ? "storey " : "",
            bimFilterState_.materialFilterEnabled ? "material " : "",
            bimFilterState_.disciplineFilterEnabled ? "discipline " : "",
            bimFilterState_.phaseFilterEnabled ? "phase " : "",
            bimFilterState_.fireRatingFilterEnabled ? "fire rating " : "",
            bimFilterState_.loadBearingFilterEnabled ? "load-bearing " : "",
            bimFilterState_.statusFilterEnabled ? "status " : "",
            bimFilterState_.disciplinePreset !=
                    container::renderer::BimDisciplinePreset::None
                ? "preset "
                : "",
            bimPhaseTimelineUiState_.enabled ? "timeline " : "",
            (bimFilterState_.isolateSelection || bimFilterState_.hideSelection)
                ? "selection"
                : "");

        if (bimInspection.hasSelection) {
          if (ImGui::SmallButton("Use selected type") &&
              !bimInspection.type.empty()) {
            bimFilterState_.typeFilterEnabled = true;
            bimFilterState_.type = bimInspection.type;
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Use selected storey") && !selectedStoreyName.empty())
            selectStoreyFilter(selectedStoreyName, selectedStoreyId());
          ImGui::SameLine();
          const std::string selectedMaterial =
              !bimInspection.materialName.empty()
                  ? bimInspection.materialName
                  : bimInspection.materialCategory;
          if (ImGui::SmallButton("Use selected material") &&
              !selectedMaterial.empty()) {
            bimFilterState_.materialFilterEnabled = true;
            bimFilterState_.material = selectedMaterial;
          }
        }

        if (bimQuickFilterSearch_.empty()) {
          ImGui::TextDisabled("Type to search exposed BIM type, storey, "
                              "material, phase, and status values");
        } else if (ImGui::BeginTable("BimQuickFilterMatches", 3,
                                     ImGuiTableFlags_Borders |
                                         ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp |
                                         ImGuiTableFlags_ScrollY |
                                         ImGuiTableFlags_ScrollX,
                                     ImVec2(0.0f, 220.0f), 800.0f)) {
          ImGui::TableSetupColumn("Category");
          ImGui::TableSetupColumn("Value");
          ImGui::TableSetupColumn("Action");
          ImGui::TableSetupScrollFreeze(0, 1);
          ImGui::TableHeadersRow();
          size_t totalMatches = 0u;
          auto drawFilterMatch = [&](const char *category, const std::string &value,
                                     const std::string &id, auto use) {
            if (!ContainsCaseInsensitive(value, bimQuickFilterSearch_)) return;
            ++totalMatches;
            ImGui::PushID(category);
            ImGui::PushID(static_cast<int>(ImHashData(id.data(), id.size())));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(category);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", value.c_str());
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Use")) use();
            ImGui::PopID();
            ImGui::PopID();
          };
          auto drawFilterMatches =
              [&](const char *category, std::span<const std::string> values,
                  bool &filterEnabled, std::string &filterValue) {
                for (const std::string &value : values) {
                  drawFilterMatch(category, value, value, [&] {
                    filterEnabled = true;
                    filterValue = value;
                  });
                }
              };
          drawFilterMatches("Type", bimInspection.elementTypes,
                            bimFilterState_.typeFilterEnabled,
                            bimFilterState_.type);
          for (const auto &storey : bimInspection.elementStoreys)
            drawFilterMatch("Storey", storey, storey, [&] { selectStoreyFilter(storey); });
          ImGui::PushID("Exact storeys");
          for (const auto &range : storeyRanges) {
            if (range.storeyId.empty()) continue;
            drawFilterMatch("Storey", bimStoreyDisplayName(range.label, range.storeyId),
                            range.storeyId, [&] { applyStoreyFilter(range); });
          }
          ImGui::PopID();
          drawFilterMatches("Material", bimInspection.elementMaterials,
                            bimFilterState_.materialFilterEnabled,
                            bimFilterState_.material);
          drawFilterMatches("Discipline", bimInspection.elementDisciplines,
                            bimFilterState_.disciplineFilterEnabled,
                            bimFilterState_.discipline);
          drawFilterMatches("Phase", bimInspection.elementPhases,
                            bimFilterState_.phaseFilterEnabled,
                            bimFilterState_.phase);
          drawFilterMatches("Fire rating", bimInspection.elementFireRatings,
                            bimFilterState_.fireRatingFilterEnabled,
                            bimFilterState_.fireRating);
          drawFilterMatches("Load-bearing",
                            bimInspection.elementLoadBearingValues,
                            bimFilterState_.loadBearingFilterEnabled,
                            bimFilterState_.loadBearing);
          drawFilterMatches("Status", bimInspection.elementStatuses,
                            bimFilterState_.statusFilterEnabled,
                            bimFilterState_.status);
          ImGui::EndTable();
          if (totalMatches == 0u) {
            ImGui::TextDisabled("No filter values match the search");
          }
        }
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("Selection Sets")) {
        ImGui::InputText("Selection set name", &bimSelectionSetNameInput_);
        auto makeSelectionSetLabel = [&]() {
          if (!bimSelectionSetNameInput_.empty()) {
            return bimSelectionSetNameInput_;
          }
          return "Selection Set " + std::to_string(nextBimSelectionSetId_);
        };
        auto makeSelectionSetMember = [&]() {
          BimSelectionSetMemberState member{};
          member.label = BimMeasurementSelectionLabel(bimInspection);
          member.type = bimInspection.type;
          member.storey = !bimInspection.storeyName.empty()
                              ? bimInspection.storeyName
                              : bimInspection.storeyId;
          member.material = !bimInspection.materialName.empty()
                                ? bimInspection.materialName
                                : bimInspection.materialCategory;
          member.snapshot = currentViewpoint();
          if (!bimInspection.federated) member.snapshot.bimModelPath = bimInspection.modelPath;
          member.snapshot.selectedBimObjectIndex = bimInspection.federated
              ? std::numeric_limits<uint32_t>::max() : bimInspection.selectedObjectIndex;
          member.snapshot.selectedBimGuid = bimInspection.guid;
          member.snapshot.selectedBimType = bimInspection.type;
          member.snapshot.selectedBimSourceId = bimInspection.sourceId;
          member.snapshot.bimFilter = bimFilterState_;
          member.snapshot.phaseTimeline = bimPhaseTimelineUiState_;
          return member;
        };
        auto addSelectionMemberToSet = [&](BimSelectionSetState &set,
                                           BimSelectionSetMemberState member) {
          const auto duplicate = std::ranges::find_if(
              set.members, [&](const BimSelectionSetMemberState &existing) {
                const auto &lhs = existing.snapshot;
                const auto &rhs = member.snapshot;
                if (bimInspection.federated) {
                  // Runtime indices can be reassigned when a discipline is reloaded.
                  return !lhs.selectedBimSourceId.empty() && lhs.selectedBimSourceId == rhs.selectedBimSourceId &&
                      (lhs.selectedBimGuid.empty() || rhs.selectedBimGuid.empty() || lhs.selectedBimGuid == rhs.selectedBimGuid);
                }
                return lhs.selectedBimObjectIndex ==
                           rhs.selectedBimObjectIndex ||
                       (!lhs.selectedBimGuid.empty() &&
                        lhs.selectedBimGuid == rhs.selectedBimGuid) ||
                       (!lhs.selectedBimSourceId.empty() &&
                        lhs.selectedBimSourceId == rhs.selectedBimSourceId);
              });
          if (duplicate != set.members.end()) {
            statusMessage_ = "Selection set already contains " + member.label;
            return;
          }
          set.members.push_back(std::move(member));
          statusMessage_ = "Added BIM selection to " + set.label;
        };

        if (ImGui::SmallButton("Create selection set")) {
          BimSelectionSetState set{};
          set.id = nextBimSelectionSetId_++;
          set.label = makeSelectionSetLabel();
          set.sourceScope = BimSelectionSetScope(bimInspection);
          bimSelectionSets_.push_back(std::move(set));
          selectedBimSelectionSetIndex_ =
              static_cast<int>(bimSelectionSets_.size()) - 1;
        }
        if (bimInspection.hasSelection) {
          ImGui::SameLine();
          if (ImGui::SmallButton("Create set from selection")) {
            BimSelectionSetState set{};
            set.id = nextBimSelectionSetId_++;
            set.label = makeSelectionSetLabel();
            set.sourceScope = BimSelectionSetScope(bimInspection);
            set.members.push_back(makeSelectionSetMember());
            bimSelectionSets_.push_back(std::move(set));
            selectedBimSelectionSetIndex_ =
                static_cast<int>(bimSelectionSets_.size()) - 1;
            statusMessage_ = "Created BIM selection set";
          }
        }

        if (bimSelectionSets_.empty()) {
          selectedBimSelectionSetIndex_ = -1;
          ImGui::TextDisabled("No BIM selection sets");
        } else {
          selectedBimSelectionSetIndex_ =
              std::clamp(selectedBimSelectionSetIndex_, 0,
                         static_cast<int>(bimSelectionSets_.size()) - 1);
          const std::string preview =
              bimSelectionSets_[static_cast<size_t>(
                                    selectedBimSelectionSetIndex_)]
                  .label;
          if (ImGui::BeginCombo("Active selection set", preview.c_str())) {
            for (size_t i = 0; i < bimSelectionSets_.size(); ++i) {
              const bool selected =
                  selectedBimSelectionSetIndex_ == static_cast<int>(i);
              if (ImGui::Selectable(bimSelectionSets_[i].label.c_str(),
                                    selected)) {
                selectedBimSelectionSetIndex_ = static_cast<int>(i);
              }
              if (selected) {
                ImGui::SetItemDefaultFocus();
              }
            }
            ImGui::EndCombo();
          }

          BimSelectionSetState &set = bimSelectionSets_[static_cast<size_t>(
              selectedBimSelectionSetIndex_)];
          ImGui::Text("Members: %zu", set.members.size());
          if (bimInspection.hasSelection) {
            if (ImGui::SmallButton("Add selection to set")) {
              addSelectionMemberToSet(set, makeSelectionSetMember());
            }
          } else {
            ImGui::BeginDisabled();
            ImGui::SmallButton("Add selection to set");
            ImGui::EndDisabled();
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Clear set")) {
            set.members.clear();
            statusMessage_ = "Cleared BIM selection set";
          }
          ImGui::SameLine();
          const bool deleteSet = ImGui::SmallButton("Delete set");

          int removeMemberIndex = -1;
          if (!deleteSet && !set.members.empty() &&
              ImGui::BeginTable("BimSelectionSetMembers", 5,
                                ImGuiTableFlags_Borders |
                                    ImGuiTableFlags_RowBg |
                                    ImGuiTableFlags_SizingStretchProp,
                                ImVec2(0.0f, 180.0f))) {
            ImGui::TableSetupColumn("Element");
            ImGui::TableSetupColumn("Type");
            ImGui::TableSetupColumn("Storey");
            ImGui::TableSetupColumn("Material");
            ImGui::TableSetupColumn("Action");
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < set.members.size(); ++i) {
              const BimSelectionSetMemberState &member = set.members[i];
              ImGui::PushID(static_cast<int>(i));
              ImGui::TableNextRow();
              ImGui::TableNextColumn();
              ImGui::TextWrapped("%s", member.label.c_str());
              if (bimInspection.federated) {
                const auto source = ifcSourceLabel(member.snapshot.selectedBimSourceId);
                if (!source.empty()) {
                  ImGui::TextDisabled("%.*s", static_cast<int>(source.size()), source.data());
                }
              }
              ImGui::TableNextColumn();
              ImGui::TextWrapped("%s", member.type.c_str());
              ImGui::TableNextColumn();
              ImGui::TextWrapped("%s", member.storey.c_str());
              ImGui::TableNextColumn();
              ImGui::TextWrapped("%s", member.material.c_str());
              ImGui::TableNextColumn();
              if (ImGui::SmallButton("Restore")) {
                const bool restored = restoreViewpoint
                                          ? restoreViewpoint(member.snapshot)
                                          : false;
                statusMessage_ =
                    restored ? "Restored BIM selection set member"
                             : "Failed to restore BIM selection set member";
              }
              ImGui::SameLine();
              if (ImGui::SmallButton("Remove")) {
                removeMemberIndex = static_cast<int>(i);
              }
              ImGui::PopID();
            }
            ImGui::EndTable();
          }
          if (deleteSet) {
            bimSelectionSets_.erase(bimSelectionSets_.begin() + selectedBimSelectionSetIndex_);
            selectedBimSelectionSetIndex_ = std::min(
                selectedBimSelectionSetIndex_, static_cast<int>(bimSelectionSets_.size()) - 1);
            statusMessage_ = "Deleted BIM selection set";
          } else if (removeMemberIndex >= 0) {
            set.members.erase(set.members.begin() + removeMemberIndex);
          }
        }
        ImGui::TextDisabled("Selection sets are stored in UI memory; "
                            "multi-select rendering is not connected");
        ImGui::TreePop();
      }

      drawBimHardClashPanel(bimInspection);
      drawBimSunHoursPanel(bimInspection);

      if (focusBimProperties) {
        ImGui::SetNextItemOpen(true);
        if (!bimInspection.hasSelection || bimInspection.properties.empty()) {
          ImGui::SetKeyboardFocusHere();
          ImGui::SetNavCursorVisible(true);
        }
      }
      if (ImGui::TreeNode("Property Browser")) {
        if (bimInspection.hasSelection) {
          if (focusBimProperties) ImGui::SetNextItemOpen(true);
          if (ImGui::TreeNode("Extended properties")) {
            if (bimInspection.properties.empty()) {
              ImGui::TextDisabled(
                  "No generic element properties are exposed for this element");
            } else {
              ImGui::TextUnformatted("Property search");
              if (focusBimProperties) {
                ImGui::SetKeyboardFocusHere();
                ImGui::SetNavCursorVisible(true);
              }
              ImGui::SetNextItemWidth(-FLT_MIN);
              ImGui::InputText("##PropertySearch", &bimPropertySearch_,
                               ImGuiInputTextFlags_AutoSelectAll);
              ScrollBimInputIntoViewOnFocusRequest();
              ImGui::BeginDisabled(bimPropertySearch_.empty());
              if (ImGui::SmallButton("Clear property search")) {
                bimPropertySearch_.clear();
              }
              ImGui::EndDisabled();
              const auto matchedProperties =
                  bimRelationshipBrowserCache_.filteredPropertyIndices(
                      bimInspection.selectedObjectIndex,
                      bimInspection.properties, bimPropertySearch_,
                      PropertyMatchesSearch);
              auto &propertyPage =
                  bimRelationshipBrowserCache_.extendedPropertiesPage;
              DrawBimBrowserPageControls(
                  "BimExtendedPropertiesPage", propertyPage,
                  matchedProperties.size());
              if (ImGui::BeginTable(
                      "BimExtendedProperties", 4,
                      ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingStretchProp |
                          ImGuiTableFlags_ScrollY,
                      ImVec2(0.0f, 220.0f * ImGui::GetStyle().FontScaleDpi))) {
                if (propertyPage.takeScrollReset()) {
                  ImGui::SetScrollY(0.0f);
                }
                ImGui::TableSetupColumn("Set", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableHeadersRow();
                for (size_t i = propertyPage.begin(matchedProperties.size());
                     i < propertyPage.end(matchedProperties.size()); ++i) {
                  const container::renderer::BimElementProperty &property =
                      bimInspection.properties[matchedProperties[i]];
                  ImGui::TableNextRow();
                  ImGui::TableNextColumn();
                  ImGui::TextWrapped("%s", property.set.c_str());
                  ImGui::TableNextColumn();
                  ImGui::TextWrapped("%s", property.name.c_str());
                  ImGui::TableNextColumn();
                  ImGui::TextWrapped("%s", property.value.c_str());
                  ImGui::TableNextColumn();
                  ImGui::TextWrapped("%s", property.category.c_str());
                }
                ImGui::EndTable();
                if (matchedProperties.empty()) {
                  ImGui::TextDisabled("No properties match the search");
                }
              }
            }
            ImGui::TreePop();
          }
          auto drawPropertyRow = [](const char *label,
                                    std::string_view value) {
            if (value.empty()) {
              return;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", label);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%.*s", static_cast<int>(value.size()), value.data());
          };
          auto drawPropertyIndexRow = [](const char *label, uint32_t value) {
            if (value == std::numeric_limits<uint32_t>::max()) {
              return;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", label);
            ImGui::TableNextColumn();
            ImGui::Text("%u", value);
          };
          if (ImGui::BeginTable("BimPropertyBrowser", 2,
                                ImGuiTableFlags_BordersInnerV |
                                    ImGuiTableFlags_RowBg |
                                    ImGuiTableFlags_SizingStretchProp)) {
            drawPropertyIndexRow("Object index",
                                 bimInspection.selectedObjectIndex);
            drawPropertyRow("Name", bimInspection.displayName);
            drawPropertyRow("IFC class / type", bimInspection.type);
            drawPropertyRow("Object type", bimInspection.objectType);
            drawPropertyRow("GUID", bimInspection.guid);
            if (bimInspection.federated)
              drawPropertyRow("IFC source", ifcSourceLabel(bimInspection.sourceId));
            drawPropertyRow("Source ID", BimDisplayedSourceId(bimInspection.sourceId));
            drawPropertyRow("Storey", bimInspection.storeyName);
            drawPropertyRow("Storey ID", bimInspection.storeyId);
            drawPropertyRow("Material", bimInspection.materialName);
            drawPropertyRow("Material category",
                            bimInspection.materialCategory);
            drawPropertyRow("Discipline", bimInspection.discipline);
            drawPropertyRow("Phase", bimInspection.phase);
            drawPropertyRow("Fire rating", bimInspection.fireRating);
            drawPropertyRow("Load-bearing", bimInspection.loadBearing);
            drawPropertyRow("Status", bimInspection.status);
            drawPropertyRow("Geometry", bimInspection.geometryKind);
            drawPropertyRow("Service route", bimInspection.serviceRouteGeometry);
            drawPropertyIndexRow("Source element",
                                 bimInspection.sourceElementIndex);
            drawPropertyIndexRow("Mesh", bimInspection.meshId);
            drawPropertyIndexRow("Source material",
                                 bimInspection.sourceMaterialIndex);
            drawPropertyIndexRow("Render material",
                                 bimInspection.materialIndex);
            drawPropertyIndexRow("Semantic type", bimInspection.semanticTypeId);
            ImGui::EndTable();
          }
        } else {
          ImGui::TextDisabled("No selected BIM element");
          ImGui::TextDisabled(
              "Select an element to inspect generic properties");
        }
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("IFC Relationships")) {
        const container::renderer::BimRelationshipGraph *relationshipGraph =
            bimInspection.relationshipGraph;
        if (relationshipGraph != nullptr) {
          ImGui::Text("Graph: %zu nodes, %zu edges",
                      relationshipGraph->nodes().size(),
                      relationshipGraph->edges().size());
          ImGui::InputText("Relationship search", &bimRelationshipSearch_);
          ImGui::SameLine();
          if (ImGui::SmallButton("Clear relationship search")) {
            bimRelationshipSearch_.clear();
          }
          const auto hits =
              bimRelationshipBrowserCache_.search(bimRelationshipSearch_);
          if (!bimRelationshipSearch_.empty()) {
            auto &searchPage = bimRelationshipBrowserCache_.searchPage;
            DrawBimBrowserPageControls(
                "BimRelationshipSearchPage", searchPage, hits.size());
            if (hits.empty()) {
              ImGui::TextDisabled("No graph matches");
            } else if (ImGui::BeginTable("BimRelationshipSearchResults", 3,
                                         ImGuiTableFlags_Borders |
                                             ImGuiTableFlags_RowBg |
                                             ImGuiTableFlags_SizingStretchProp |
                                             ImGuiTableFlags_ScrollY |
                                             ImGuiTableFlags_ScrollX,
                                         ImVec2(0.0f, 140.0f), 800.0f)) {
              if (searchPage.takeScrollReset()) {
                ImGui::SetScrollY(0.0f);
              }
              ImGui::TableSetupColumn("Object");
              ImGui::TableSetupColumn("Reason");
              ImGui::TableSetupColumn("Match");
              ImGui::TableSetupScrollFreeze(0, 1);
              ImGui::TableHeadersRow();
              for (size_t i = searchPage.begin(hits.size());
                   i < searchPage.end(hits.size()); ++i) {
                const auto &hit = hits[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%u", hit.objectIndex);
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", hit.reason.c_str());
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", hit.matchedText.c_str());
              }
              ImGui::EndTable();
            }
          }
        }
        if (bimInspection.hasSelection) {
          auto drawRelationshipRow =
              [&](const char *relationship, std::string_view value,
                  const char *actionLabel,
                  const std::function<void()> &applyAction) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", relationship);
                ImGui::TableNextColumn();
                if (value.empty()) {
                  ImGui::TextDisabled("not assigned");
                } else {
                  ImGui::TextWrapped("%.*s", static_cast<int>(value.size()), value.data());
                }
                ImGui::TableNextColumn();
                if (value.empty()) {
                  ImGui::BeginDisabled();
                }
                if (ImGui::SmallButton(actionLabel)) {
                  applyAction();
                }
                if (value.empty()) {
                  ImGui::EndDisabled();
                }
              };
          const std::string selectedStorey = !bimInspection.storeyName.empty()
                                                 ? bimInspection.storeyName
                                                 : bimInspection.storeyId;
          const std::string selectedMaterial =
              !bimInspection.materialName.empty()
                  ? bimInspection.materialName
                  : bimInspection.materialCategory;
          const std::string selectedType = !bimInspection.objectType.empty()
                                               ? bimInspection.objectType
                                               : bimInspection.type;
          if (relationshipGraph != nullptr) {
            const auto selectedEdges =
                bimRelationshipBrowserCache_.selectedEdgeIndices(
                    bimInspection.selectedObjectIndex);
            auto &selectedEdgesPage =
                bimRelationshipBrowserCache_.selectedEdgesPage;
            DrawBimBrowserPageControls(
                "BimSelectedRelationshipPage", selectedEdgesPage,
                selectedEdges.size());
            if (!selectedEdges.empty() &&
                ImGui::BeginTable(
                    "BimSelectedRelationshipEdges", 4,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                        ImGuiTableFlags_SizingStretchProp |
                        ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX,
                    ImVec2(0.0f, 150.0f), 900.0f)) {
              if (selectedEdgesPage.takeScrollReset()) {
                ImGui::SetScrollY(0.0f);
              }
              ImGui::TableSetupColumn("Relationship");
              ImGui::TableSetupColumn("Direction");
              ImGui::TableSetupColumn("Related node");
              ImGui::TableSetupColumn("Label");
              ImGui::TableSetupScrollFreeze(0, 1);
              ImGui::TableHeadersRow();
              const auto nodes = relationshipGraph->nodes();
              const auto edges = relationshipGraph->edges();
              for (size_t i = selectedEdgesPage.begin(selectedEdges.size());
                   i < selectedEdgesPage.end(selectedEdges.size()); ++i) {
                const auto &edge = edges[selectedEdges[i]];
                const bool selectedIsFrom = nodes[edge.from].objectIndex ==
                                            bimInspection.selectedObjectIndex;
                const auto &relatedNode =
                    selectedIsFrom ? nodes[edge.to] : nodes[edge.from];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const auto kind = renderer::bimRelationshipKindLabel(edge.kind);
                ImGui::TextWrapped("%.*s", static_cast<int>(kind.size()),
                                   kind.data());
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", selectedIsFrom ? "out" : "in");
                ImGui::TableNextColumn();
                DrawRelationshipNodeLabel(relatedNode);
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", edge.label.c_str());
              }
              ImGui::EndTable();
            }
          }
          if (ImGui::BeginTable("BimIfcRelationshipBrowser", 3,
                                ImGuiTableFlags_Borders |
                                    ImGuiTableFlags_RowBg |
                                    ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Relationship");
            ImGui::TableSetupColumn("Current element");
            ImGui::TableSetupColumn("Action");
            ImGui::TableHeadersRow();
            const auto storeyId = selectedStoreyId();
            const auto storeyDisplay = bimStoreyDisplayName(selectedStorey, storeyId);
            drawRelationshipRow("Spatial containment", storeyDisplay,
                                "Filter related storey", [&]() {
                                  selectStoreyFilter(selectedStorey, storeyId);
                                  statusMessage_ =
                                      "Filtered BIM relationship storey: " +
                                      storeyDisplay;
                                });
            drawRelationshipRow("Material assignment", selectedMaterial,
                                "Filter related material", [&]() {
                                  bimFilterState_.materialFilterEnabled = true;
                                  bimFilterState_.material = selectedMaterial;
                                  statusMessage_ =
                                      "Filtered BIM relationship material: " +
                                      selectedMaterial;
                                });
            drawRelationshipRow("Type/classification", selectedType,
                                "Filter related type", [&]() {
                                  bimFilterState_.typeFilterEnabled = true;
                                  bimFilterState_.type = selectedType;
                                  statusMessage_ =
                                      "Filtered BIM relationship type: " +
                                      selectedType;
                                });
            drawRelationshipRow(
                "Identity",
                !bimInspection.guid.empty() ? std::string_view(bimInspection.guid)
                                            : BimDisplayedSourceId(bimInspection.sourceId),
                "Copy via selection set", [&]() {
                  BimSelectionSetState set{};
                  set.id = nextBimSelectionSetId_++;
                  set.label = "IFC relationship selection";
                  set.sourceScope = BimSelectionSetScope(bimInspection);
                  BimSelectionSetMemberState member{};
                  member.label = BimMeasurementSelectionLabel(bimInspection);
                  member.type = bimInspection.type;
                  member.storey = selectedStorey;
                  member.material = selectedMaterial;
                  member.snapshot = currentViewpoint();
                  if (!bimInspection.federated) member.snapshot.bimModelPath = bimInspection.modelPath;
                  member.snapshot.selectedBimObjectIndex = bimInspection.federated
                      ? std::numeric_limits<uint32_t>::max() : bimInspection.selectedObjectIndex;
                  member.snapshot.selectedBimGuid = bimInspection.guid;
                  member.snapshot.selectedBimType = bimInspection.type;
                  member.snapshot.selectedBimSourceId = bimInspection.sourceId;
                  member.snapshot.bimFilter = bimFilterState_;
                  member.snapshot.phaseTimeline = bimPhaseTimelineUiState_;
                  set.members.push_back(std::move(member));
                  bimSelectionSets_.push_back(std::move(set));
                  selectedBimSelectionSetIndex_ =
                      static_cast<int>(bimSelectionSets_.size()) - 1;
                  statusMessage_ = "Created IFC relationship selection set";
                });
            ImGui::EndTable();
          }
          const auto graphPropertySets =
              relationshipGraph != nullptr
                  ? relationshipGraph->propertySetsForObject(
                        bimInspection.selectedObjectIndex)
                  : std::span<const container::renderer::BimPropertySetGroup>{};
          if (!graphPropertySets.empty()) {
            auto &propertySetsPage =
                bimRelationshipBrowserCache_.propertySetsPage;
            DrawBimBrowserPageControls("BimPropertySetsPage", propertySetsPage,
                                       graphPropertySets.size());
            for (size_t setIndex =
                     propertySetsPage.begin(graphPropertySets.size());
                 setIndex < propertySetsPage.end(graphPropertySets.size());
                 ++setIndex) {
              const auto &group = graphPropertySets[setIndex];
              ImGui::PushID(static_cast<int>(setIndex));
              const std::string label =
                  group.set + " (" + std::to_string(group.properties.size()) +
                  ")";
              if (ImGui::TreeNode(label.c_str())) {
                auto &groupPage =
                    bimRelationshipBrowserCache_.propertyPage(setIndex);
                DrawBimBrowserPageControls(
                    "BimPropertySetPropertiesPage", groupPage,
                    group.properties.size());
                if (ImGui::BeginTable(
                        "BimIfcPropertySetProperties", 3,
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                            ImGuiTableFlags_SizingStretchProp |
                            ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX,
                        ImVec2(0.0f, 180.0f), 900.0f)) {
                  if (groupPage.takeScrollReset()) {
                    ImGui::SetScrollY(0.0f);
                  }
                  ImGui::TableSetupColumn("Name");
                  ImGui::TableSetupColumn("Value");
                  ImGui::TableSetupColumn("Category");
                  ImGui::TableSetupScrollFreeze(0, 1);
                  ImGui::TableHeadersRow();
                  for (size_t propertyIndex =
                           groupPage.begin(group.properties.size());
                       propertyIndex < groupPage.end(group.properties.size());
                       ++propertyIndex) {
                    const auto &property = group.properties[propertyIndex];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", property.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", property.value.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", property.category.c_str());
                  }
                  ImGui::EndTable();
                }
                ImGui::TreePop();
              }
              ImGui::PopID();
            }
          } else if (bimInspection.properties.empty()) {
            ImGui::TextDisabled(
                "No property-set relationships are exposed for this element");
          } else {
            const auto propertySummary =
                bimRelationshipBrowserCache_.propertySummary(
                    bimInspection.selectedObjectIndex,
                    bimInspection.properties);
            auto &summaryPage =
                bimRelationshipBrowserCache_.propertySummaryPage;
            DrawBimBrowserPageControls("BimPropertySetSummaryPage", summaryPage,
                                       propertySummary.size());
            if (ImGui::BeginTable(
                    "BimIfcPropertySetSummary", 3,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                        ImGuiTableFlags_SizingStretchProp |
                        ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX,
                    ImVec2(0.0f, 160.0f), 800.0f)) {
              if (summaryPage.takeScrollReset()) {
                ImGui::SetScrollY(0.0f);
              }
              ImGui::TableSetupColumn("Property set");
              ImGui::TableSetupColumn("Category");
              ImGui::TableSetupColumn("Properties");
              ImGui::TableSetupScrollFreeze(0, 1);
              ImGui::TableHeadersRow();
              for (size_t i = summaryPage.begin(propertySummary.size());
                   i < summaryPage.end(propertySummary.size()); ++i) {
                const auto &summary = propertySummary[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", summary.set.c_str());
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", summary.category.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%zu", summary.propertyCount);
              }
              ImGui::EndTable();
            }
          }
        } else {
          ImGui::TextDisabled(
              "Select an element to browse inferred IFC relationships");
        }
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("Spatial Browser")) {
        if (bimInspection.relationshipGraph != nullptr &&
            !bimInspection.relationshipGraph->edges().empty() &&
            ImGui::TreeNode("Graph spatial edges")) {
          detail::drawBimGraphSpatialEdges(*bimInspection.relationshipGraph,
                                          bimRelationshipBrowserCache_);
          ImGui::TreePop();
        }
        if (bimInspection.elementStoreyRanges.empty() &&
            bimInspection.elementStoreys.empty()) {
          ImGui::TextDisabled("No spatial hierarchy exposed by renderer");
        } else if (!bimInspection.elementStoreyRanges.empty()) {
          const int storeyRangeCount = static_cast<int>(std::min<size_t>(
              bimInspection.elementStoreyRanges.size(),
              static_cast<size_t>(std::numeric_limits<int>::max())));
          if (selectedBimStoreyRangeIndex_ >= storeyRangeCount) {
            selectedBimStoreyRangeIndex_ = storeyRangeCount - 1;
          }
          if (selectedBimStoreyRangeIndex_ < 0 && bimFilterState_.storeyFilterEnabled) {
            const auto active = findStoreyRange(bimFilterState_.storey, bimFilterState_.storeyId);
            if (active != storeyRanges.end())
              selectedBimStoreyRangeIndex_ = static_cast<int>(active - storeyRanges.begin());
          }
          auto selectRelativePlanStorey = [&](int delta) {
            if (storeyRangeCount <= 0) {
              return;
            }
            if (selectedBimStoreyRangeIndex_ < 0) {
              selectedBimStoreyRangeIndex_ =
                  delta < 0 ? storeyRangeCount - 1 : 0;
              return;
            }
            selectedBimStoreyRangeIndex_ = std::clamp(
                selectedBimStoreyRangeIndex_ + delta, 0, storeyRangeCount - 1);
          };
          std::string planStoreyPreviewLabel = "Select storey";
          if (selectedBimStoreyRangeIndex_ >= 0) {
            const auto &range = storeyRanges[selectedBimStoreyRangeIndex_];
            planStoreyPreviewLabel = bimStoreyDisplayName(range.label, range.storeyId);
          }
          const char *planStoreyPreview = planStoreyPreviewLabel.c_str();
          if (ImGui::BeginCombo("Plan storey", planStoreyPreview)) {
            if (ImGui::Selectable("Select storey",
                                  selectedBimStoreyRangeIndex_ < 0)) {
              selectedBimStoreyRangeIndex_ = -1;
            }
            ImGuiListClipper storeyClipper;
            storeyClipper.Begin(storeyRangeCount,
                                ImGui::GetTextLineHeightWithSpacing());
            if (ImGui::IsWindowAppearing() &&
                selectedBimStoreyRangeIndex_ >= 0) {
              storeyClipper.IncludeItemByIndex(selectedBimStoreyRangeIndex_);
            }
            while (storeyClipper.Step()) {
              for (int i = storeyClipper.DisplayStart;
                   i < storeyClipper.DisplayEnd; ++i) {
                const auto &storeyRange =
                    bimInspection.elementStoreyRanges[static_cast<size_t>(i)];
                const bool selected = selectedBimStoreyRangeIndex_ == i;
                if (selectableBimStorey(bimStoreyRangeLabel(storeyRange),
                                       storeyRange.storeyId, selected)) {
                  selectedBimStoreyRangeIndex_ = i;
                }
                if (selected) {
                  ImGui::SetItemDefaultFocus();
                }
              }
            }
            ImGui::EndCombo();
          }
          if (ImGui::SmallButton("Previous storey")) {
            selectRelativePlanStorey(-1);
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Next storey")) {
            selectRelativePlanStorey(1);
          }

          const bool hasPlanStorey =
              selectedBimStoreyRangeIndex_ >= 0 &&
              selectedBimStoreyRangeIndex_ < storeyRangeCount;
          if (hasPlanStorey) {
            const auto &storeyRange =
                bimInspection.elementStoreyRanges[static_cast<size_t>(
                    selectedBimStoreyRangeIndex_)];
            ImGui::Text("Plan navigation storey: %s  %.2f..%.2f",
                        bimStoreyDisplayName(storeyRange.label, storeyRange.storeyId).c_str(),
                        storeyRange.minElevation,
                        storeyRange.maxElevation);
          }
          if (!hasPlanStorey) {
            ImGui::BeginDisabled();
          }
          if (ImGui::SmallButton("Show storey only")) {
            const auto &storeyRange =
                bimInspection.elementStoreyRanges[static_cast<size_t>(
                    selectedBimStoreyRangeIndex_)];
            applyStoreyFilter(storeyRange);
            statusMessage_ =
                "Applied storey visibility preset: " +
                bimStoreyDisplayName(storeyRange.label, storeyRange.storeyId);
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Plan slice preset")) {
            const auto &storeyRange =
                bimInspection.elementStoreyRanges[static_cast<size_t>(
                    selectedBimStoreyRangeIndex_)];
            applyStoreyPlanSlice(storeyRange, true);
            statusMessage_ = "Applied storey plan preset: " +
                bimStoreyDisplayName(storeyRange.label, storeyRange.storeyId);
          }
          if (!hasPlanStorey) {
            ImGui::EndDisabled();
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Clear storey preset")) {
            clearStoreyPlanPreset();
            statusMessage_ = "Cleared storey visibility preset";
          }

          auto &storeysPage = bimRelationshipBrowserCache_.storeysPage;
          DrawBimBrowserPageControls(
              "BimSpatialStoreysPage", storeysPage,
              bimInspection.elementStoreyRanges.size());
          if (ImGui::BeginTable(
                  "BimSpatialStoreys", 4,
                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                      ImGuiTableFlags_SizingStretchProp |
                      ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX,
                  ImVec2(0.0f, 220.0f), 800.0f)) {
            if (storeysPage.takeScrollReset()) {
              ImGui::SetScrollY(0.0f);
            }
            ImGui::TableSetupColumn("Storey");
            ImGui::TableSetupColumn("Elevation");
            ImGui::TableSetupColumn("Objects");
            ImGui::TableSetupColumn("Preset");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (size_t i = storeysPage.begin(
                     bimInspection.elementStoreyRanges.size());
                 i < storeysPage.end(bimInspection.elementStoreyRanges.size());
                 ++i) {
              const auto &storeyRange = bimInspection.elementStoreyRanges[i];
              if (storeyRange.storeyId.empty())
                ImGui::PushID(static_cast<int>(i));
              else
                ImGui::PushID(static_cast<int>(ImHashData(storeyRange.storeyId.data(),
                                                         storeyRange.storeyId.size())));
              ImGui::TableNextRow();
              ImGui::TableNextColumn();
              ImGui::TextWrapped("%s",
                  bimStoreyDisplayName(storeyRange.label, storeyRange.storeyId).c_str());
              ImGui::TableNextColumn();
              ImGui::Text("%.2f..%.2f", storeyRange.minElevation,
                          storeyRange.maxElevation);
              ImGui::TableNextColumn();
              ImGui::Text("%zu", storeyRange.objectCount);
              ImGui::TableNextColumn();
              if (ImGui::SmallButton("Filter")) {
                selectedBimStoreyRangeIndex_ = static_cast<int>(i);
                applyStoreyFilter(storeyRange);
              }
              ImGui::SameLine();
              if (ImGui::SmallButton("Plan")) {
                selectedBimStoreyRangeIndex_ = static_cast<int>(i);
                applyStoreyPlanSlice(storeyRange, true);
              }
              if (floorSliceMatchesStorey(storeyRange)) {
                ImGui::SameLine();
                ImGui::TextDisabled("active");
              }
              ImGui::PopID();
            }
            ImGui::EndTable();
          }
        } else {
          auto &storeysPage = bimRelationshipBrowserCache_.storeysPage;
          DrawBimBrowserPageControls("BimNamedStoreysPage", storeysPage,
                                     bimInspection.elementStoreys.size());
          if (ImGui::BeginChild("BimStoreyList", ImVec2(0.0f, 220.0f))) {
            if (storeysPage.takeScrollReset()) {
              ImGui::SetScrollY(0.0f);
            }
            for (size_t i =
                     storeysPage.begin(bimInspection.elementStoreys.size());
                 i < storeysPage.end(bimInspection.elementStoreys.size());
                 ++i) {
              ImGui::PushID(static_cast<int>(i));
              if (ImGui::SmallButton("Filter")) {
                selectStoreyFilter(bimInspection.elementStoreys[i]);
              }
              ImGui::SameLine();
              ImGui::TextWrapped("%s", bimInspection.elementStoreys[i].c_str());
              ImGui::PopID();
            }
          }
          ImGui::EndChild();
          ImGui::TextDisabled(
              "Storey elevation ranges are not exposed for plan slicing");
        }
        ImGui::TreePop();
      }

      std::string currentTypeLabel =
          bimFilterState_.typeFilterEnabled && !bimFilterState_.type.empty()
              ? bimFilterState_.type
              : "All types";
      const bool currentTypeKnown =
          !bimFilterState_.typeFilterEnabled ||
          std::ranges::contains(bimInspection.elementTypes,
                                bimFilterState_.type);
      if (!currentTypeKnown) {
        currentTypeLabel = "All types";
        bimFilterState_.typeFilterEnabled = false;
        bimFilterState_.type.clear();
      }
      if (ImGui::BeginCombo("Type filter", currentTypeLabel.c_str())) {
        const bool allSelected = !bimFilterState_.typeFilterEnabled;
        if (ImGui::Selectable("All types", allSelected)) {
          bimFilterState_.typeFilterEnabled = false;
          bimFilterState_.type.clear();
        }
        if (allSelected) {
          ImGui::SetItemDefaultFocus();
        }
        for (const std::string &type : bimInspection.elementTypes) {
          const bool selected =
              bimFilterState_.typeFilterEnabled && bimFilterState_.type == type;
          if (ImGui::Selectable(type.c_str(), selected)) {
            bimFilterState_.typeFilterEnabled = true;
            bimFilterState_.type = type;
          }
          if (selected) {
            ImGui::SetItemDefaultFocus();
          }
        }
        ImGui::EndCombo();
      }
      std::string currentStoreyLabel = "All storeys";
      if (bimFilterState_.storeyFilterEnabled) {
        if (bimFilterState_.storeyId.empty()) {
          if (!bimFilterState_.storey.empty()) currentStoreyLabel = bimFilterState_.storey;
        } else {
          const auto active = findStoreyRange({}, bimFilterState_.storeyId);
          const auto &name = active == storeyRanges.end() ? bimFilterState_.storey : active->label;
          currentStoreyLabel = bimStoreyDisplayName(name, bimFilterState_.storeyId);
        }
      }
      if (bimFilterState_.storeyFilterEnabled && bimFilterState_.storeyId.empty() &&
          !std::ranges::contains(bimInspection.elementStoreys, bimFilterState_.storey)) {
        const bool floorSliceUsesStoreyFilter =
            sectionPlaneState_.enabled && sectionPlaneAxis_ == 1 &&
            sectionPlaneState_.normal.y < 0.0f &&
            bimFilterState_.storeyFilterEnabled &&
            !bimFilterState_.storey.empty();
        currentStoreyLabel = "All storeys";
        clearStoreyFilter();
        if (floorSliceUsesStoreyFilter) {
          sectionPlaneState_ = {};
          sectionPlaneAxis_ = 1;
        }
      }
      if (ImGui::BeginCombo("Storey filter", currentStoreyLabel.c_str())) {
        const bool allSelected = !bimFilterState_.storeyFilterEnabled;
        if (ImGui::Selectable("All storeys", allSelected)) {
          clearStoreyFilter();
        }
        if (allSelected) {
          ImGui::SetItemDefaultFocus();
        }
        for (const std::string &storey : bimInspection.elementStoreys) {
          const bool selected = storeyFilterMatches(storey);
          if (ImGui::Selectable(storey.c_str(), selected)) {
            selectStoreyFilter(storey);
          }
          if (selected) {
            ImGui::SetItemDefaultFocus();
          }
        }
        for (const auto &range : storeyRanges) {
          if (range.storeyId.empty()) continue;
          const bool selected = storeyFilterMatches(range.label, range.storeyId);
          if (selectableBimStorey(bimStoreyDisplayName(range.label, range.storeyId),
                                range.storeyId, selected))
            applyStoreyFilter(range);
          if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
      }
      if (!bimInspection.elementStoreyRanges.empty()) {
        std::string currentFloorSliceLabel = "No floor slice";
        if (sectionPlaneState_.enabled && sectionPlaneAxis_ == 1 &&
            sectionPlaneState_.normal.y < 0.0f &&
            bimFilterState_.storeyFilterEnabled &&
            (!bimFilterState_.storey.empty() || !bimFilterState_.storeyId.empty())) {
          currentFloorSliceLabel = currentStoreyLabel;
        }
        if (ImGui::BeginCombo("Floor slice", currentFloorSliceLabel.c_str())) {
          const bool noSliceSelected = !sectionPlaneState_.enabled ||
                                       sectionPlaneAxis_ != 1 ||
                                       sectionPlaneState_.normal.y >= 0.0f;
          if (ImGui::Selectable("No floor slice", noSliceSelected)) {
            sectionPlaneState_.enabled = false;
          }
          if (noSliceSelected) {
            ImGui::SetItemDefaultFocus();
          }
          for (const container::renderer::BimStoreyRange &storeyRange :
               bimInspection.elementStoreyRanges) {
            const bool selected = floorSliceMatchesStorey(storeyRange);
            if (selectableBimStorey(bimStoreyRangeLabel(storeyRange),
                                   storeyRange.storeyId, selected))
              applyStoreyPlanSlice(storeyRange, false);
            if (selected) {
              ImGui::SetItemDefaultFocus();
            }
          }
          ImGui::EndCombo();
        }
      }
      std::string currentMaterialLabel =
          bimFilterState_.materialFilterEnabled &&
                  !bimFilterState_.material.empty()
              ? bimFilterState_.material
              : "All materials";
      const bool currentMaterialKnown =
          !bimFilterState_.materialFilterEnabled ||
          std::ranges::contains(bimInspection.elementMaterials,
                                bimFilterState_.material);
      if (!currentMaterialKnown) {
        currentMaterialLabel = "All materials";
        bimFilterState_.materialFilterEnabled = false;
        bimFilterState_.material.clear();
      }
      if (ImGui::BeginCombo("Material filter", currentMaterialLabel.c_str())) {
        const bool allSelected = !bimFilterState_.materialFilterEnabled;
        if (ImGui::Selectable("All materials", allSelected)) {
          bimFilterState_.materialFilterEnabled = false;
          bimFilterState_.material.clear();
        }
        if (allSelected) {
          ImGui::SetItemDefaultFocus();
        }
        for (const std::string &material : bimInspection.elementMaterials) {
          const bool selected = bimFilterState_.materialFilterEnabled &&
                                bimFilterState_.material == material;
          if (ImGui::Selectable(material.c_str(), selected)) {
            bimFilterState_.materialFilterEnabled = true;
            bimFilterState_.material = material;
          }
          if (selected) {
            ImGui::SetItemDefaultFocus();
          }
        }
        ImGui::EndCombo();
      }
      if (ImGui::BeginCombo(
              "Discipline preset",
              BimDisciplinePresetLabel(bimFilterState_.disciplinePreset))) {
        for (const auto preset :
             {container::renderer::BimDisciplinePreset::None,
              container::renderer::BimDisciplinePreset::Architecture,
              container::renderer::BimDisciplinePreset::MepXray}) {
          const bool selected = bimFilterState_.disciplinePreset == preset;
          if (ImGui::Selectable(BimDisciplinePresetLabel(preset), selected)) {
            bimFilterState_.disciplinePreset = preset;
          }
          if (selected) {
            ImGui::SetItemDefaultFocus();
          }
        }
        ImGui::EndCombo();
      }
      drawStringFilterCombo("Discipline filter", "All disciplines",
                            bimInspection.elementDisciplines,
                            bimFilterState_.disciplineFilterEnabled,
                            bimFilterState_.discipline);
      drawStringFilterCombo(
          "Phase filter", "All phases", bimInspection.elementPhases,
          bimFilterState_.phaseFilterEnabled, bimFilterState_.phase);
      if (ImGui::TreeNode("Phase Timeline")) {
        ImGui::Checkbox("Enable phase timeline",
                        &bimPhaseTimelineUiState_.enabled);
        if (bimInspection.elementPhases.empty()) {
          ImGui::TextDisabled("No phase metadata");
        } else {
          const uint32_t maxPhaseIndex = static_cast<uint32_t>(
              std::min<size_t>(bimInspection.elementPhases.size() - 1u,
                               std::numeric_limits<uint32_t>::max()));
          bimPhaseTimelineUiState_.activePhaseIndex =
              std::min(bimPhaseTimelineUiState_.activePhaseIndex,
                       maxPhaseIndex);
          const std::string &activePhase =
              bimInspection.elementPhases
                  [static_cast<size_t>(
                      bimPhaseTimelineUiState_.activePhaseIndex)];
          if (ImGui::BeginCombo("Active phase", activePhase.c_str())) {
            for (size_t i = 0; i < bimInspection.elementPhases.size(); ++i) {
              const bool selected =
                  bimPhaseTimelineUiState_.activePhaseIndex ==
                  static_cast<uint32_t>(std::min<size_t>(
                      i, std::numeric_limits<uint32_t>::max()));
              if (ImGui::Selectable(bimInspection.elementPhases[i].c_str(),
                                    selected)) {
                bimPhaseTimelineUiState_.activePhaseIndex =
                    static_cast<uint32_t>(std::min<size_t>(
                        i, std::numeric_limits<uint32_t>::max()));
              }
              if (selected) {
                ImGui::SetItemDefaultFocus();
              }
            }
            ImGui::EndCombo();
          }
        }
        ImGui::Checkbox("Show existing",
                        &bimPhaseTimelineUiState_.showExisting);
        ImGui::Checkbox("Show new", &bimPhaseTimelineUiState_.showNew);
        ImGui::Checkbox("Show demolished",
                        &bimPhaseTimelineUiState_.showDemolished);
        ImGui::Checkbox("Ghost future",
                        &bimPhaseTimelineUiState_.ghostFuture);
        ImGui::TreePop();
      }
      drawBimConstructionSchedule();
      drawStringFilterCombo("Fire rating filter", "All fire ratings",
                            bimInspection.elementFireRatings,
                            bimFilterState_.fireRatingFilterEnabled,
                            bimFilterState_.fireRating);
      drawStringFilterCombo("Load-bearing filter", "All load-bearing values",
                            bimInspection.elementLoadBearingValues,
                            bimFilterState_.loadBearingFilterEnabled,
                            bimFilterState_.loadBearing);
      drawStringFilterCombo(
          "Status filter", "All statuses", bimInspection.elementStatuses,
          bimFilterState_.statusFilterEnabled, bimFilterState_.status);
      if (!bimInspection.hasSelection) {
        ImGui::BeginDisabled();
      }
      if (ImGui::Checkbox("Isolate selected",
                          &bimFilterState_.isolateSelection) &&
          bimFilterState_.isolateSelection) {
        bimFilterState_.hideSelection = false;
      }
      if (ImGui::Checkbox("Hide selected", &bimFilterState_.hideSelection) &&
          bimFilterState_.hideSelection) {
        bimFilterState_.isolateSelection = false;
      }
      if (!bimInspection.hasSelection) {
        bimFilterState_.isolateSelection = false;
        bimFilterState_.hideSelection = false;
        ImGui::EndDisabled();
      } else if (bimFilterState_.isolateSelection) {
        if (bimFilterState_.typeFilterEnabled &&
            bimFilterState_.type != bimInspection.type) {
          if (bimInspection.type.empty()) {
            bimFilterState_.typeFilterEnabled = false;
            bimFilterState_.type.clear();
          } else {
            bimFilterState_.type = bimInspection.type;
          }
        }
        if (bimFilterState_.storeyFilterEnabled &&
            (bimFilterState_.storeyId.empty() ? bimFilterState_.storey != selectedStoreyName
                                             : bimFilterState_.storeyId != bimInspection.storeyId)) {
          if (selectedStoreyName.empty())
            clearStoreyFilter();
          else
            selectStoreyFilter(selectedStoreyName, selectedStoreyId());
        }
        const std::string selectedMaterial =
            !bimInspection.materialName.empty()
                ? bimInspection.materialName
                : bimInspection.materialCategory;
        if (bimFilterState_.materialFilterEnabled &&
            bimFilterState_.material != selectedMaterial) {
          if (selectedMaterial.empty()) {
            bimFilterState_.materialFilterEnabled = false;
            bimFilterState_.material.clear();
          } else {
            bimFilterState_.material = selectedMaterial;
          }
        }
        auto syncSelectionFilter = [](bool &filterEnabled,
                                      std::string &filterValue,
                                      const std::string &selectedValue) {
          if (!filterEnabled || filterValue == selectedValue) {
            return;
          }
          if (selectedValue.empty()) {
            filterEnabled = false;
            filterValue.clear();
          } else {
            filterValue = selectedValue;
          }
        };
        syncSelectionFilter(bimFilterState_.disciplineFilterEnabled,
                            bimFilterState_.discipline,
                            bimInspection.discipline);
        syncSelectionFilter(bimFilterState_.phaseFilterEnabled,
                            bimFilterState_.phase, bimInspection.phase);
        syncSelectionFilter(bimFilterState_.fireRatingFilterEnabled,
                            bimFilterState_.fireRating,
                            bimInspection.fireRating);
        syncSelectionFilter(bimFilterState_.loadBearingFilterEnabled,
                            bimFilterState_.loadBearing,
                            bimInspection.loadBearing);
        syncSelectionFilter(bimFilterState_.statusFilterEnabled,
                            bimFilterState_.status, bimInspection.status);
      }
      if (bimFilterState_.hideSelection && bimFilterState_.isolateSelection) {
        bimFilterState_.hideSelection = false;
      }
      if (bimFilterState_.typeFilterEnabled && bimFilterState_.type.empty()) {
        bimFilterState_.typeFilterEnabled = false;
      }
      if (bimFilterState_.storeyFilterEnabled &&
          bimFilterState_.storey.empty() && bimFilterState_.storeyId.empty()) {
        clearStoreyFilter();
      }
      if (bimFilterState_.materialFilterEnabled &&
          bimFilterState_.material.empty()) {
        bimFilterState_.materialFilterEnabled = false;
      }
      if (bimFilterState_.disciplineFilterEnabled &&
          bimFilterState_.discipline.empty()) {
        bimFilterState_.disciplineFilterEnabled = false;
      }
      if (bimFilterState_.phaseFilterEnabled && bimFilterState_.phase.empty()) {
        bimFilterState_.phaseFilterEnabled = false;
      }
      if (bimFilterState_.fireRatingFilterEnabled &&
          bimFilterState_.fireRating.empty()) {
        bimFilterState_.fireRatingFilterEnabled = false;
      }
      if (bimFilterState_.loadBearingFilterEnabled &&
          bimFilterState_.loadBearing.empty()) {
        bimFilterState_.loadBearingFilterEnabled = false;
      }
      if (bimFilterState_.statusFilterEnabled &&
          bimFilterState_.status.empty()) {
        bimFilterState_.statusFilterEnabled = false;
      }

      if (ImGui::TreeNode("Layer Visibility")) {
        bool layerStateChanged = false;
        layerStateChanged |=
            ImGui::Checkbox("Point-cloud visibility",
                            &bimLayerVisibilityState_.pointCloudVisible);
        layerStateChanged |= ImGui::Checkbox(
            "Curve visibility", &bimLayerVisibilityState_.curvesVisible);
        ImGui::Separator();
        layerStateChanged |=
            ImGui::Checkbox("Clash markers",
                            &bimLayerVisibilityState_.clashLayerVisible);
        layerStateChanged |=
            ImGui::Checkbox("Issue markers",
                            &bimLayerVisibilityState_.markupLayerVisible);
        if (layerStateChanged) {
          statusMessage_ = "Layer visibility updated";
        }
        ImGui::Text("Active issue pins: %zu", bimIssueOverlayPins().size());
        ImGui::TextDisabled(
            "Point-cloud and curve toggles mask their BIM draw lists");
        ImGui::TreePop();
      }

      if (ImGui::TreeNode("LOD / Streaming")) {
        ImGui::Text("Loaded BIM objects: %zu", bimInspection.objectCount);
        ImGui::Text("Mesh / point / curve objects: %zu / %zu / %zu",
                    bimInspection.meshObjectCount,
                    bimInspection.pointObjectCount,
                    bimInspection.curveObjectCount);
        ImGui::Text("Visible draw lists: opaque %zu, transparent %zu",
                    bimInspection.opaqueDrawCount,
                    bimInspection.transparentDrawCount);
        ImGui::Text("Point draws: %zu / %zu",
                    bimInspection.pointOpaqueDrawCount,
                    bimInspection.pointTransparentDrawCount);
        ImGui::Text("Curve draws: %zu / %zu",
                    bimInspection.curveOpaqueDrawCount,
                    bimInspection.curveTransparentDrawCount);
        ImGui::Text("Native point draws: %zu / %zu",
                    bimInspection.nativePointOpaqueDrawCount,
                    bimInspection.nativePointTransparentDrawCount);
        ImGui::Text("Native curve draws: %zu / %zu",
                    bimInspection.nativeCurveOpaqueDrawCount,
                    bimInspection.nativeCurveTransparentDrawCount);
        ImGui::Text("Meshlet clusters: %zu (%zu source, %zu estimated)",
                    bimInspection.meshletClusterCount,
                    bimInspection.meshletSourceClusterCount,
                    bimInspection.meshletEstimatedClusterCount);
        ImGui::Text("Cluster refs / max LOD: %zu / %u",
                    bimInspection.meshletObjectReferenceCount,
                    bimInspection.meshletMaxLodLevel);
        ImGui::Text(
            "GPU residency: %zu objects, %zu clusters, %.2f MB, compute %s%s",
            bimInspection.meshletGpuResidentObjectCount,
            bimInspection.meshletGpuResidentClusterCount,
            static_cast<double>(bimInspection.meshletGpuBufferBytes) /
                (1024.0 * 1024.0),
            bimInspection.meshletGpuComputeReady ? "ready" : "offline",
            bimInspection.meshletGpuDispatchPending ? ", pending" : "");
        ImGui::Text("Optimized metadata cacheable: %s",
                    bimInspection.optimizedModelMetadataCacheable ? "yes"
                                                                  : "no");
        ImGui::Text(
            "Optimized metadata cache: %s",
            !bimInspection.optimizedModelMetadataCacheStatus.empty()
                ? bimInspection.optimizedModelMetadataCacheStatus.c_str()
            : bimInspection.optimizedModelMetadataCacheHit     ? "hit"
            : bimInspection.optimizedModelMetadataCacheWritten ? "written"
                                                               : "not written");
        if (!bimInspection.optimizedModelMetadataCacheKey.empty()) {
          TextWrappedPathValue("Cache key",
                               bimInspection.optimizedModelMetadataCacheKey);
        }
        if (!bimInspection.optimizedModelMetadataCachePath.empty()) {
          TextWrappedPathValue("Cache path",
                               bimInspection.optimizedModelMetadataCachePath);
        }
        ImGui::Text("Floor plan draws: %zu", bimInspection.floorPlanDrawCount);
        ImGui::Separator();
        ImGui::Checkbox("Auto LOD request", &bimLodStreamingUiState_.autoLod);
        ImGui::Checkbox("Draw budget enabled",
                        &bimLodStreamingUiState_.drawBudgetEnabled);
        if (!bimLodStreamingUiState_.drawBudgetEnabled) {
          ImGui::BeginDisabled();
        }
        ImGui::SliderInt("Max visible BIM objects",
                         &bimLodStreamingUiState_.drawBudgetMaxObjects, 100,
                         200000);
        if (!bimLodStreamingUiState_.drawBudgetEnabled) {
          ImGui::EndDisabled();
        }
        ImGui::SliderInt("LOD bias", &bimLodStreamingUiState_.lodBias, -4, 4);
        ImGui::SliderFloat("Screen error pixels",
                           &bimLodStreamingUiState_.screenErrorPixels, 0.25f,
                           16.0f, "%.2f");
        ImGui::Checkbox("Pause streaming request",
                        &bimLodStreamingUiState_.pauseStreamingRequest);
        ImGui::Checkbox("Keep visible storeys resident",
                        &bimLodStreamingUiState_.keepVisibleStoreysResident);
        bimLodStreamingUiState_.drawBudgetMaxObjects = std::clamp(
            bimLodStreamingUiState_.drawBudgetMaxObjects, 100, 200000);
        bimFilterState_.drawBudgetEnabled =
            bimLodStreamingUiState_.drawBudgetEnabled;
        bimFilterState_.drawBudgetMaxObjects =
            bimLodStreamingUiState_.drawBudgetEnabled
                ? static_cast<uint32_t>(
                      bimLodStreamingUiState_.drawBudgetMaxObjects)
                : 0u;
        ImGui::Text("Budget visible: %zu objects (%zu mesh), %zu cluster refs",
                    bimInspection.drawBudgetVisibleObjectCount,
                    bimInspection.drawBudgetVisibleMeshObjectCount,
                    bimInspection.drawBudgetVisibleMeshletClusterCount);
        ImGui::Text("Budget max LOD: %u",
                    bimInspection.drawBudgetVisibleMaxLodLevel);
        ImGui::TextDisabled(
            "Draw budget preserves BIM object identity; meshlet residency buffers are GPU-side and cacheable for streaming decisions");
        ImGui::TreePop();
      }

      ImGui::Separator();
      ImGui::Checkbox("Floor plan overlay", &bimFloorPlanOverlayState_.enabled);
      if (bimFloorPlanOverlayState_.enabled) {
        static constexpr const char *kFloorPlanElevationModeLabels[] = {
            "Projected on ground", "Source elevation"};
        int floorPlanElevationMode =
            static_cast<int>(bimFloorPlanOverlayState_.elevationMode);
        if (ImGui::Combo("Floor plan elevation", &floorPlanElevationMode,
                         kFloorPlanElevationModeLabels,
                         IM_ARRAYSIZE(kFloorPlanElevationModeLabels))) {
          bimFloorPlanOverlayState_.elevationMode =
              static_cast<BimFloorPlanElevationMode>(
                  std::clamp(floorPlanElevationMode, 0, 1));
        }
        ImGui::Checkbox("Floor plan depth test",
                        &bimFloorPlanOverlayState_.depthTest);
        const auto route = container::renderer::bimFloorPlanViewportRoute(
            activeRenderEngine_, gBufferViewMode_, bimFloorPlanOverlayState_.depthTest);
        using container::renderer::BimFloorPlanViewportRoute;
        const bool hasLinework = !bimInspection.hasFloorPlanLineworkForView ||
            bimInspection.hasFloorPlanLineworkForView(bimFloorPlanOverlayState_.elevationMode);
        if (!hasLinework) {
          ImGui::TextWrapped("No floor-plan linework matches this elevation and the current BIM filters.");
        } else if (route == BimFloorPlanViewportRoute::ExcludedByDisplayMode) {
          ImGui::TextWrapped("This display mode hides floor plans. Select Lit to see the overlay.");
        } else if (route == BimFloorPlanViewportRoute::Overview) {
          ImGui::TextWrapped("Overview shows the floor plan in the Lit tile.");
        } else if (route == BimFloorPlanViewportRoute::DiagnosticGrayscale) {
          ImGui::TextWrapped("This display mode can show floor plans in grayscale. Select Lit to see line colors.");
        }
        if (hasLinework && bimFloorPlanOverlayState_.depthTest &&
            ((route == BimFloorPlanViewportRoute::SceneColor && gBufferViewMode_ == GBufferViewMode::Lit) ||
             route == BimFloorPlanViewportRoute::Overview)) {
          ImGui::TextWrapped("Model surfaces and terrain can hide the plan. "
                             "Turn off depth testing to draw over them in Lit.");
        }
        ImGui::ColorEdit3("Floor plan color",
                          &bimFloorPlanOverlayState_.color.x);
        ImGui::SliderFloat("Floor plan opacity",
                           &bimFloorPlanOverlayState_.opacity, 0.05f, 1.0f,
                           "%.2f");
        if (lineListWideLinesSupported_) {
          ImGui::SliderFloat("Floor plan line width",
                             &bimFloorPlanOverlayState_.lineWidth, 1.0f, 8.0f,
                             "%.1f");
        } else {
          bimFloorPlanOverlayState_.lineWidth = 1.0f;
          ImGui::BeginDisabled();
          ImGui::SliderFloat("Floor plan line width",
                             &bimFloorPlanOverlayState_.lineWidth, 1.0f, 1.0f,
                             "%.1f");
          ImGui::EndDisabled();
        }
        bimFloorPlanOverlayState_.opacity =
            std::clamp(bimFloorPlanOverlayState_.opacity, 0.05f, 1.0f);
        bimFloorPlanOverlayState_.lineWidth =
            std::max(bimFloorPlanOverlayState_.lineWidth, 1.0f);
      }

      ImGui::Checkbox("Service route overlay", &bimServiceRouteOverlaySettings_.enabled);
      if (bimServiceRouteOverlaySettings_.enabled) {
        using Projection = container::renderer::BimServiceRouteProjection;
        int projection = static_cast<int>(bimServiceRouteOverlaySettings_.projection);
        if (ImGui::Combo("Route projection", &projection, "Modeled heights\0Projected plan\0")) {
          bimServiceRouteOverlaySettings_.projection =
              projection == 1 ? Projection::ProjectedPlan : Projection::SourceElevation;
        }
        ImGui::Checkbox("Plumbing routes (cyan)", &bimServiceRouteOverlaySettings_.plumbing);
        ImGui::Checkbox("Electrical routes (amber)", &bimServiceRouteOverlaySettings_.electrical);
        if (container::renderer::isReferenceRayTechnique(activeRenderEngine_)) {
          if (referenceGround_.mode != renderer::ReferenceGroundMode::ShadowMatte &&
              referencePathDisplay_ != renderer::ReferencePathDisplayMode::Beauty)
            ImGui::TextWrapped("Select Beauty to see the service route overlay.");
        } else if (gBufferViewMode_ == GBufferViewMode::Overview) {
          ImGui::TextWrapped("Overview shows service routes in the Lit tile.");
        } else if (gBufferViewMode_ != GBufferViewMode::Lit) {
          ImGui::TextWrapped("Select Lit or Overview to see the service route overlay.");
        }
      }

      ImGui::Separator();
      if (ImGui::TreeNode("Clip / Cap / Hatching")) {
        ImGui::Checkbox("Section plane", &sectionPlaneState_.enabled);
        static constexpr const char *kSectionAxisLabels[] = {"X", "Y", "Z",
                                                             "Custom"};
        int sectionAxisCombo = sectionPlaneAxis_ < 0 ? 3 : sectionPlaneAxis_;
        if (ImGui::Combo("Section axis", &sectionAxisCombo, kSectionAxisLabels,
                         IM_ARRAYSIZE(kSectionAxisLabels))) {
          switch (sectionAxisCombo) {
          case 0:
            sectionPlaneAxis_ = 0;
            sectionPlaneState_.normal = {1.0f, 0.0f, 0.0f};
            break;
          case 2:
            sectionPlaneAxis_ = 2;
            sectionPlaneState_.normal = {0.0f, 0.0f, 1.0f};
            break;
          case 3:
            sectionPlaneAxis_ = -1;
            break;
          default:
            sectionPlaneAxis_ = 1;
            sectionPlaneState_.normal = {0.0f, 1.0f, 0.0f};
            break;
          }
        }
        if (sectionPlaneAxis_ < 0) {
          if (ImGui::DragFloat3("Section normal", &sectionPlaneState_.normal.x,
                                0.01f, -1.0f, 1.0f, "%.3f")) {
            const float length = glm::length(sectionPlaneState_.normal);
            sectionPlaneState_.normal = length > 0.0001f
                                            ? sectionPlaneState_.normal / length
                                            : glm::vec3{0.0f, 1.0f, 0.0f};
          }
        }
        ImGui::SliderFloat("Section offset", &sectionPlaneState_.offset,
                           -100.0f, 100.0f, "%.3f");
        ImGui::Checkbox("Show cut plane",
                        &sectionPlaneState_.visualPlaneVisible);
        if (!sectionPlaneState_.enabled ||
            !sectionPlaneState_.visualPlaneVisible) {
          sectionPlaneState_.visualPlaneEditable = false;
        }
        if (!sectionPlaneState_.enabled ||
            !sectionPlaneState_.visualPlaneVisible) {
          ImGui::BeginDisabled();
        }
        ImGui::Checkbox("Edit cut plane as object",
                        &sectionPlaneState_.visualPlaneEditable);
        glm::vec3 sectionNormal =
            glm::length(sectionPlaneState_.normal) > 0.0001f
                ? glm::normalize(sectionPlaneState_.normal)
                : glm::vec3{0.0f, 1.0f, 0.0f};
        glm::vec3 cutPlaneOrigin = sectionNormal * sectionPlaneState_.offset;
        if (ImGui::DragFloat3("Cut plane origin", &cutPlaneOrigin.x, 0.05f,
                              -100000.0f, 100000.0f, "%.3f")) {
          sectionPlaneState_.offset = glm::dot(sectionNormal, cutPlaneOrigin);
        }
        ImGui::DragFloat("Cut plane size",
                         &sectionPlaneState_.visualPlaneSize, 0.1f, 0.1f,
                         100000.0f, "%.2f");
        ImGui::ColorEdit3("Cut plane color",
                          &sectionPlaneState_.visualPlaneColor.x);
        ImGui::SliderFloat("Cut plane opacity",
                           &sectionPlaneState_.visualPlaneOpacity, 0.05f, 1.0f,
                           "%.2f");
        ImGui::SliderFloat("Cut plane line width",
                           &sectionPlaneState_.visualPlaneLineWidth, 0.5f,
                           8.0f, "%.1f");
        if (!sectionPlaneState_.enabled ||
            !sectionPlaneState_.visualPlaneVisible) {
          ImGui::EndDisabled();
        }
        if (ImGui::SmallButton("Flip section")) {
          sectionPlaneState_.normal = -sectionPlaneState_.normal;
          sectionPlaneState_.offset = -sectionPlaneState_.offset;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Reset section")) {
          sectionPlaneState_ = {};
          sectionPlaneAxis_ = 1;
        }
        sectionPlaneState_.visualPlaneSize =
            std::clamp(sectionPlaneState_.visualPlaneSize, 0.1f, 100000.0f);
        sectionPlaneState_.visualPlaneOpacity =
            std::clamp(sectionPlaneState_.visualPlaneOpacity, 0.05f, 1.0f);
        sectionPlaneState_.visualPlaneLineWidth =
            std::clamp(sectionPlaneState_.visualPlaneLineWidth, 0.5f, 8.0f);
        ImGui::Separator();
        ImGui::Checkbox("Box clip", &bimBoxClipState_.enabled);
        if (bimBoxClipState_.enabled) {
          ImGui::Checkbox("Invert box clip", &bimBoxClipState_.invert);
          ImGui::DragFloat3("Box min", &bimBoxClipState_.min.x, 0.1f, -10000.0f,
                            10000.0f, "%.3f");
          ImGui::DragFloat3("Box max", &bimBoxClipState_.max.x, 0.1f, -10000.0f,
                            10000.0f, "%.3f");
          for (int axis = 0; axis < 3; ++axis) {
            if (bimBoxClipState_.min[axis] > bimBoxClipState_.max[axis]) {
              std::swap(bimBoxClipState_.min[axis], bimBoxClipState_.max[axis]);
            }
          }
          if (ImGui::SmallButton("Reset box clip")) {
            bimBoxClipState_ = {};
          }
          ImGui::Separator();
        }
        ImGui::Checkbox("Section cap fill",
                        &bimClipCapHatchingUiState_.capPreview);
        if (!bimClipCapHatchingUiState_.capPreview) {
          ImGui::BeginDisabled();
        }
        ImGui::ColorEdit3("Cap fill color",
                          &bimClipCapHatchingUiState_.capColor.x);
        ImGui::SliderFloat("Cap fill opacity",
                           &bimClipCapHatchingUiState_.capOpacity, 0.05f, 1.0f,
                           "%.2f");
        if (!bimClipCapHatchingUiState_.capPreview) {
          ImGui::EndDisabled();
        }
        ImGui::Checkbox("Section hatch overlay",
                        &bimClipCapHatchingUiState_.hatchingPreview);
        if (!bimClipCapHatchingUiState_.hatchingPreview) {
          ImGui::BeginDisabled();
        }
        ImGui::SliderFloat("Hatch spacing",
                           &bimClipCapHatchingUiState_.hatchSpacing, 0.05f,
                           5.0f, "%.2f");
        ImGui::SliderFloat("Hatch angle degrees",
                           &bimClipCapHatchingUiState_.hatchAngleDegrees, 0.0f,
                           180.0f, "%.1f");
        ImGui::SliderFloat("Hatch line width",
                           &bimClipCapHatchingUiState_.hatchLineWidth, 1.0f,
                           8.0f, "%.1f");
        ImGui::ColorEdit3("Hatch color",
                          &bimClipCapHatchingUiState_.hatchColor.x);
        if (!bimClipCapHatchingUiState_.hatchingPreview) {
          ImGui::EndDisabled();
        }
        ImGui::Checkbox("Per-material cut styles",
                        &bimClipCapHatchingUiState_.perMaterialCutStyles);
        if (!bimClipCapHatchingUiState_.perMaterialCutStyles) {
          ImGui::BeginDisabled();
        }
        int concreteMaterialIndex = static_cast<int>(
            bimClipCapHatchingUiState_.concreteMaterialIndex);
        int glassMaterialIndex =
            static_cast<int>(bimClipCapHatchingUiState_.glassMaterialIndex);
        ImGui::InputInt("Concrete material index", &concreteMaterialIndex);
        ImGui::SliderFloat("Concrete hatch spacing",
                           &bimClipCapHatchingUiState_.concreteHatchSpacing,
                           0.05f, 1.0f, "%.2f");
        ImGui::InputInt("Glass material index", &glassMaterialIndex);
        ImGui::SliderFloat("Glass hatch spacing",
                           &bimClipCapHatchingUiState_.glassHatchSpacing, 0.05f,
                           2.0f, "%.2f");
        bimClipCapHatchingUiState_.concreteMaterialIndex =
            static_cast<uint32_t>(std::max(concreteMaterialIndex, 0));
        bimClipCapHatchingUiState_.glassMaterialIndex =
            static_cast<uint32_t>(std::max(glassMaterialIndex, 0));
        if (!bimClipCapHatchingUiState_.perMaterialCutStyles) {
          ImGui::EndDisabled();
        }
        ImGui::Checkbox("Section marker arrows",
                        &bimClipCapHatchingUiState_.sectionMarkersPreview);
        if (!bimClipCapHatchingUiState_.sectionMarkersPreview) {
          ImGui::BeginDisabled();
        }
        ImGui::ColorEdit3("Section marker color",
                          &bimClipCapHatchingUiState_.sectionMarkerColor.x);
        ImGui::SliderFloat("Section marker line width",
                           &bimClipCapHatchingUiState_.sectionMarkerLineWidth,
                           0.5f, 8.0f, "%.1f");
        if (!bimClipCapHatchingUiState_.sectionMarkersPreview) {
          ImGui::EndDisabled();
        }
        bimClipCapHatchingUiState_.hatchSpacing =
            std::clamp(bimClipCapHatchingUiState_.hatchSpacing, 0.05f, 5.0f);
        bimClipCapHatchingUiState_.hatchAngleDegrees = std::clamp(
            bimClipCapHatchingUiState_.hatchAngleDegrees, 0.0f, 180.0f);
        bimClipCapHatchingUiState_.capOpacity =
            std::clamp(bimClipCapHatchingUiState_.capOpacity, 0.05f, 1.0f);
        bimClipCapHatchingUiState_.hatchLineWidth =
            std::clamp(bimClipCapHatchingUiState_.hatchLineWidth, 1.0f, 8.0f);
        bimClipCapHatchingUiState_.concreteHatchSpacing = std::clamp(
            bimClipCapHatchingUiState_.concreteHatchSpacing, 0.05f, 1.0f);
        bimClipCapHatchingUiState_.glassHatchSpacing =
            std::clamp(bimClipCapHatchingUiState_.glassHatchSpacing, 0.05f,
                       2.0f);
        bimClipCapHatchingUiState_.sectionMarkerLineWidth = std::clamp(
            bimClipCapHatchingUiState_.sectionMarkerLineWidth, 0.5f, 8.0f);
        ImGui::TextDisabled("Section caps rebuild when the section plane or "
                            "hatch style changes");
        ImGui::TreePop();
      }

      ImGui::Separator();
      if (ImGui::TreeNode("Measurements")) {
        int snapModeIndex = static_cast<int>(bimMeasurementSnapState_.mode);
        if (ImGui::Combo("Snap mode", &snapModeIndex,
                         kBimMeasurementSnapModeLabels.data(),
                         static_cast<int>(
                             kBimMeasurementSnapModeLabels.size()))) {
          snapModeIndex =
              std::clamp(snapModeIndex, 0,
                         static_cast<int>(
                             kBimMeasurementSnapModeLabels.size()) -
                             1);
          bimMeasurementSnapState_.mode =
              static_cast<BimMeasurementSnapMode>(snapModeIndex);
        }
        const bool snapEnabled =
            bimMeasurementSnapState_.mode != BimMeasurementSnapMode::Off;
        if (!snapEnabled) {
          ImGui::BeginDisabled();
        }
        ImGui::SliderFloat("Snap radius (px)",
                           &bimMeasurementSnapState_.maxScreenDistancePixels,
                           1.0f, 64.0f, "%.0f");
        if (!snapEnabled) {
          ImGui::EndDisabled();
        }
        bimMeasurementSnapState_.maxScreenDistancePixels = std::clamp(
            bimMeasurementSnapState_.maxScreenDistancePixels, 1.0f, 64.0f);
        ImGui::Text("Active snap: %s",
                    BimMeasurementSnapModeLabel(
                        bimMeasurementSnapState_.mode));
        ImGui::Separator();

        if (bimInspection.hasSelectionBounds) {
          const glm::vec3 dimensions =
              BimMeasurementDimensions(bimInspection.selectionBoundsSize);
          ImGui::TextUnformatted("Selected element");
          ImGui::Text("Dimensions (X/Y/Z): %.3f / %.3f / %.3f", dimensions.x,
                      dimensions.y, dimensions.z);
          ImGui::Text("Footprint (X*Z): %.3f",
                      BimMeasurementFootprintArea(dimensions));
          ImGui::Text("Volume (bounds): %.3f",
                      BimMeasurementVolume(dimensions));
          ImGui::Text("Center: %.3f, %.3f, %.3f",
                      bimInspection.selectionBoundsCenter.x,
                      bimInspection.selectionBoundsCenter.y,
                      bimInspection.selectionBoundsCenter.z);
          ImGui::Text("Live floor elevation: %.3f",
                      bimInspection.selectionFloorElevation);
        } else if (bimInspection.hasSelection) {
          ImGui::TextDisabled("Selected element has no bounds");
        } else {
          ImGui::TextDisabled("No selected BIM element");
        }

        ImGui::Separator();
        ImGui::TextUnformatted("Measurement points");
        auto captureMeasurementPoint = [&](BimMeasurementPointState &point) {
          const std::optional<BimMeasurementCapturedPoint> captured =
              container::ui::CaptureBimMeasurementPointFromSelection(
                  bimInspection, bimMeasurementSnapState_);
          if (!captured.has_value()) {
            return false;
          }
          point.captured = true;
          point.center = captured->center;
          point.objectIndex = captured->objectIndex;
          point.label = captured->label;
          point.modelPath = captured->modelPath;
          point.snapKind = captured->snapKind;
          return true;
        };
        const bool canCaptureMeasurement = bimInspection.hasSelectionBounds;
        if (!canCaptureMeasurement) {
          ImGui::BeginDisabled();
        }
        if (ImGui::SmallButton("Set A from selection")) {
          if (captureMeasurementPoint(bimMeasurementPointA_)) {
            statusMessage_ =
                "Set BIM measurement A from " + bimMeasurementPointA_.label;
          }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Set B from selection")) {
          if (captureMeasurementPoint(bimMeasurementPointB_)) {
            statusMessage_ =
                "Set BIM measurement B from " + bimMeasurementPointB_.label;
          }
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Set C from selection")) {
          if (captureMeasurementPoint(bimMeasurementPointC_)) {
            statusMessage_ =
                "Set BIM measurement C from " + bimMeasurementPointC_.label;
          }
        }
        if (!canCaptureMeasurement) {
          ImGui::EndDisabled();
        }
        ImGui::SameLine();
        const bool hasMeasurementPoint =
            bimMeasurementPointA_.captured || bimMeasurementPointB_.captured ||
            bimMeasurementPointC_.captured;
        if (!hasMeasurementPoint) {
          ImGui::BeginDisabled();
        }
        if (ImGui::SmallButton("Clear measurement")) {
          bimMeasurementPointA_ = {};
          bimMeasurementPointB_ = {};
          bimMeasurementPointC_ = {};
          statusMessage_ = "Cleared BIM measurement";
        }
        if (!hasMeasurementPoint) {
          ImGui::EndDisabled();
        }

        auto drawMeasurementPoint = [](const char *name,
                                       const BimMeasurementPointState &point) {
          if (!point.captured) {
            ImGui::TextDisabled("%s: not set", name);
            return;
          }
          ImGui::TextWrapped("%s: %s", name, point.label.c_str());
          ImGui::Text("  Object: %u  Point: %.3f, %.3f, %.3f",
                      point.objectIndex, point.center.x, point.center.y,
                      point.center.z);
        };
        drawMeasurementPoint("A", bimMeasurementPointA_);
        drawMeasurementPoint("B", bimMeasurementPointB_);
        drawMeasurementPoint("C", bimMeasurementPointC_);

        if (bimMeasurementPointA_.captured && bimMeasurementPointB_.captured) {
          const container::renderer::BimMeasurementResult measurement =
              container::renderer::ComputeBimMeasurement(
                  bimMeasurementPointA_.center, bimMeasurementPointB_.center);
          const float elevationAxisAngleDegrees =
              BimMeasurementElevationAxisAngleDegrees(measurement);
          float angleDegrees = 0.0f;
          float polygonArea = 0.0f;
          if (bimMeasurementPointC_.captured) {
            angleDegrees = container::renderer::ComputeBimAngleDegrees(
                bimMeasurementPointA_.center, bimMeasurementPointB_.center,
                bimMeasurementPointC_.center);
            const std::array<glm::vec3, 3> polygon{
                bimMeasurementPointA_.center, bimMeasurementPointB_.center,
                bimMeasurementPointC_.center};
            polygonArea = container::renderer::ComputeBimPolygonArea(
                polygon, {0.0f, 0.0f, 0.0f});
          }
          ImGui::Text("Distance: %.3f", measurement.distance);
          ImGui::Text("Horizontal distance: %.3f",
                      measurement.horizontalDistance);
          ImGui::Text("Elevation delta: %.3f", measurement.elevationDelta);
          ImGui::Text("Slope angle: %.2f deg", measurement.angleDegrees);
          ImGui::Text("Angle to elevation axis: %.2f deg",
                      elevationAxisAngleDegrees);
          if (bimMeasurementPointC_.captured) {
            ImGui::Text("Angle A-B-C: %.2f deg", angleDegrees);
            ImGui::Text("Polygon area A/B/C: %.3f", polygonArea);
          } else {
            ImGui::TextDisabled("Angle A-B-C: --");
            ImGui::TextDisabled("Polygon area A/B/C: --");
          }
          if (ImGui::SmallButton("Save measurement annotation")) {
            BimMeasurementAnnotationState annotation{};
            annotation.id = nextBimMeasurementAnnotationId_++;
            annotation.label = "Measurement " + std::to_string(annotation.id);
            annotation.pointA = bimMeasurementPointA_;
            annotation.pointB = bimMeasurementPointB_;
            annotation.pointC = bimMeasurementPointC_;
            annotation.hasPointC = bimMeasurementPointC_.captured;
            annotation.distance = measurement.distance;
            annotation.horizontalDistance = measurement.horizontalDistance;
            annotation.elevationDelta = measurement.elevationDelta;
            annotation.slopeAngleDegrees = measurement.angleDegrees;
            annotation.elevationAxisAngleDegrees = elevationAxisAngleDegrees;
            annotation.angleDegrees = angleDegrees;
            annotation.polygonArea = polygonArea;
            bimMeasurementAnnotations_.push_back(std::move(annotation));
            selectedBimMeasurementAnnotationIndex_ =
                static_cast<int>(bimMeasurementAnnotations_.size()) - 1;
            statusMessage_ = "Saved BIM measurement annotation";
          }
        } else {
          ImGui::TextDisabled("Set A and B from selected BIM centers");
        }

        ImGui::Separator();
        ImGui::TextUnformatted("Measurement annotations");
        if (bimMeasurementAnnotations_.empty()) {
          selectedBimMeasurementAnnotationIndex_ = -1;
          ImGui::TextDisabled("No saved measurement annotations");
        } else {
          if (selectedBimMeasurementAnnotationIndex_ >=
              static_cast<int>(bimMeasurementAnnotations_.size())) {
            selectedBimMeasurementAnnotationIndex_ =
                static_cast<int>(bimMeasurementAnnotations_.size()) - 1;
          }
          if (ImGui::SmallButton("Clear annotations")) {
            bimMeasurementAnnotations_.clear();
            selectedBimMeasurementAnnotationIndex_ = -1;
            statusMessage_ = "Cleared BIM measurement annotations";
          }
          int eraseAnnotationIndex = -1;
          if (!bimMeasurementAnnotations_.empty() &&
              ImGui::BeginTable("BimMeasurementAnnotations", 8,
                                ImGuiTableFlags_Borders |
                                    ImGuiTableFlags_RowBg |
                                    ImGuiTableFlags_SizingStretchProp,
                                ImVec2(0.0f, 180.0f))) {
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Distance");
            ImGui::TableSetupColumn("Horizontal");
            ImGui::TableSetupColumn("Elevation");
            ImGui::TableSetupColumn("Axis angle");
            ImGui::TableSetupColumn("Angle");
            ImGui::TableSetupColumn("Area");
            ImGui::TableSetupColumn("Action");
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < bimMeasurementAnnotations_.size(); ++i) {
              const BimMeasurementAnnotationState &annotation =
                  bimMeasurementAnnotations_[i];
              ImGui::PushID(static_cast<int>(i));
              ImGui::TableNextRow();
              ImGui::TableNextColumn();
              const bool selected =
                  selectedBimMeasurementAnnotationIndex_ == static_cast<int>(i);
              if (ImGui::Selectable(annotation.label.c_str(), selected,
                                    ImGuiSelectableFlags_SpanAllColumns)) {
                selectedBimMeasurementAnnotationIndex_ = static_cast<int>(i);
              }
              std::string annotationTooltip =
                  annotation.pointA.label + " to " + annotation.pointB.label;
              if (annotation.hasPointC) {
                annotationTooltip += " to " + annotation.pointC.label;
              }
              ShowItemTooltip(annotationTooltip);
              ImGui::TableNextColumn();
              ImGui::Text("%.3f", annotation.distance);
              ImGui::TableNextColumn();
              ImGui::Text("%.3f", annotation.horizontalDistance);
              ImGui::TableNextColumn();
              ImGui::Text("%.3f", annotation.elevationDelta);
              ImGui::TableNextColumn();
              ImGui::Text("%.2f deg", annotation.elevationAxisAngleDegrees);
              ImGui::TableNextColumn();
              if (annotation.hasPointC) {
                ImGui::Text("%.2f deg", annotation.angleDegrees);
              } else {
                ImGui::TextDisabled("--");
              }
              ImGui::TableNextColumn();
              if (annotation.hasPointC) {
                ImGui::Text("%.3f", annotation.polygonArea);
              } else {
                ImGui::TextDisabled("--");
              }
              ImGui::TableNextColumn();
              if (ImGui::SmallButton("Delete")) {
                eraseAnnotationIndex = static_cast<int>(i);
              }
              ImGui::PopID();
            }
            ImGui::EndTable();
          }
          if (eraseAnnotationIndex >= 0) {
            bimMeasurementAnnotations_.erase(
                bimMeasurementAnnotations_.begin() + eraseAnnotationIndex);
            if (bimMeasurementAnnotations_.empty()) {
              selectedBimMeasurementAnnotationIndex_ = -1;
            } else {
              selectedBimMeasurementAnnotationIndex_ = std::min<int>(
                  selectedBimMeasurementAnnotationIndex_,
                  static_cast<int>(bimMeasurementAnnotations_.size()) - 1);
            }
          }
        }
        ImGui::TreePop();
      }

      ImGui::Separator();
      if (focusBimViewpoints) ImGui::SetNextItemOpen(true);
      if (ImGui::TreeNode("Viewpoints")) {
        const auto sameLineForViewpointButton = [](const char *label) {
          const ImGuiStyle &style = ImGui::GetStyle();
          const float rightEdge = ImGui::GetCursorScreenPos().x +
                                  ImGui::GetContentRegionAvail().x;
          const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
          if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= rightEdge)
            ImGui::SameLine();
        };
        if (ImGui::SmallButton("Capture viewpoint")) {
          ViewpointSnapshotState snapshot = currentViewpoint();
          snapshot.label =
              "Viewpoint " + std::to_string(nextViewpointSnapshotId_++);
          const std::string selectionLabel =
              ViewpointSnapshotSelectionLabel(snapshot);
          if (selectionLabel != "None") {
            snapshot.label += " - " + selectionLabel;
          }
          auto viewpoint = std::make_unique<bcf::BcfVisualizationInfo>();
          viewpoint->snapshot = std::move(snapshot);
          storedViewpoints_.push_back(std::move(viewpoint));
          const size_t index = storedViewpoints_.size() - 1u;
          selectedViewpointSnapshotIndex_ =
              static_cast<int>(index);
          statusMessage_ = "Captured " + ViewpointSnapshotDisplayName(
                                             storedViewpoints_.back()->snapshot,
                                             index);
        }

        auto normalizedCurrentViewpoint = [&]() {
          ViewpointSnapshotState snapshot = currentViewpoint();
          if (snapshot.label.empty()) {
            snapshot.label = "Current viewpoint";
          }
          return snapshot;
        };
        auto saveBcfViewpoint = [&](const ViewpointSnapshotState &snapshot,
                                    const bcf::BcfViewpointMarkup &markup) {
          try {
            const auto path = container::util::pathFromUtf8(bcfViewpointPath_);
            if (path.has_parent_path()) {
              std::error_code directoryError;
              std::filesystem::create_directories(path.parent_path(), directoryError);
              if (directoryError) {
                statusMessage_ = "Failed to create BCF viewpoint directory: " +
                                 container::util::pathToUtf8(path.parent_path());
                return;
              }
            }
            statusMessage_ = bcf::SaveVisualizationInfo(snapshot, markup, path)
                ? "Exported BCF viewpoint: " + bcfViewpointPath_
                : "Failed to export BCF viewpoint: " + bcfViewpointPath_;
          } catch (const std::filesystem::filesystem_error &) {
            statusMessage_ = "Could not use the BCF export path: " + bcfViewpointPath_;
          }
        };
        auto makeBcfTopicFolder = [&](const ViewpointSnapshotState &snapshot,
                                      uint32_t topicId) {
          bcf::BcfTopicFolder topic{};
          const std::string topicGuid =
              "container-topic-" + std::to_string(topicId);
          const std::string viewpointGuid =
              "container-viewpoint-" + std::to_string(topicId);
          topic.markup.topic.guid = topicGuid;
          topic.markup.topic.title = TrimAscii(bcfTopicTitleInput_).empty()
                                         ? "BIM issue"
                                         : TrimAscii(bcfTopicTitleInput_);
          topic.markup.topic.status = TrimAscii(bcfTopicStatusInput_).empty()
                                          ? "Open"
                                          : TrimAscii(bcfTopicStatusInput_);
          topic.markup.topic.priority = TrimAscii(bcfTopicPriorityInput_);
          topic.markup.topic.labels = SplitBcfTopicLabels(bcfTopicLabelsInput_);
          topic.markup.topic.tags = {"Container"};

          bcf::BcfTopicViewpoint viewpoint{};
          viewpoint.markup.guid = viewpointGuid;
          viewpoint.markup.viewpointFile = "viewpoint-0001.bcfv";
          viewpoint.snapshot = snapshot;
          if (bimInspection.hasSelection) {
            bcf::BcfPin pin{};
            pin.guid = bcf::StablePinGuid(bimInspection.guid,
                                          bimInspection.sourceId, topicGuid);
            pin.label = BimMeasurementSelectionLabel(bimInspection);
            pin.hasLocation = true;
            pin.location = bimInspection.hasSelectionBounds
                               ? bimInspection.selectionBoundsCenter
                               : snapshot.camera.position;
            pin.ifcGuid = bimInspection.guid;
            pin.sourceId = bimInspection.sourceId;
            viewpoint.markup.pins.push_back(std::move(pin));
          }
          topic.markup.viewpoints.push_back(viewpoint.markup);
          topic.viewpoints.push_back(std::move(viewpoint));

          const std::string commentText = TrimAscii(bcfTopicCommentInput_);
          if (!commentText.empty()) {
            bcf::BcfComment comment{};
            comment.guid = "container-comment-" + std::to_string(topicId);
            comment.author = "Container";
            comment.text = commentText;
            comment.viewpointGuid = viewpointGuid;
            topic.markup.comments.push_back(std::move(comment));
          }
          return topic;
        };
        auto bcfTopicLabel = [](const BcfTopicArchiveEntryState &entry) {
          const auto &title = entry.topic->markup.topic.title;
          return title.empty() ? "BCF topic " + std::to_string(entry.id)
                               : title;
        };
        auto showBcfTopicPins = [&](const BcfTopicArchiveEntryState &entry) {
          bcfIssueOverlayPins_.clear();
          activeStandaloneBcfViewpoint_ = nullptr;
          if (entry.viewpointIndex >= entry.topic->viewpoints.size()) {
            return;
          }
          const auto &viewpoint = entry.topic->viewpoints[entry.viewpointIndex];
          if (viewpoint.snapshot &&
              ViewpointSnapshotModelMismatch(*viewpoint.snapshot,
                                             bimInspection)) {
            return;
          }
          bcfIssueOverlayPins_ =
              container::renderer::exportBcfPinsAsIssueOverlayMarkers(
                  viewpoint.markup);
          if (bcfIssueOverlayPins_.empty() && viewpoint.snapshot) {
            const std::string label = bcfTopicLabel(entry);
            const auto addComponentPin = [&](const std::string &guid,
                                             const std::string &sourceId) {
              if (!guid.empty() || !sourceId.empty()) {
                bcfIssueOverlayPins_.push_back({.label = label,
                                               .ifcGuid = guid,
                                               .sourceId = sourceId,
                                               .hasPosition = false});
              }
            };
            const auto &snapshot = *viewpoint.snapshot;
            addComponentPin(snapshot.selectedBimGuid,
                            snapshot.selectedBimSourceId);
            for (const auto &component : snapshot.additionalBimSelections) {
              addComponentPin(component.guid, component.sourceId);
            }
          }
          if (!bcfIssueOverlayPins_.empty()) {
            bimLayerVisibilityState_.markupLayerVisible = true;
          }
        };
        auto storeBcfTopicArchiveEntries =
            [&](std::span<bcf::BcfTopicFolder> topics,
                const std::filesystem::path &path) {
              if (topics.empty()) {
                return;
              }
              const std::string pathLabel = path.string();
              std::vector<BcfTopicArchiveEntryState> entries;
              entries.reserve(topics.size());
              uint32_t nextId = nextBcfTopicArchiveId_;
              for (auto &topic : topics) {
                BcfTopicArchiveEntryState entry{};
                entry.id = nextId++;
                entry.path = pathLabel;
                const auto firstCamera = std::ranges::find_if(
                    topic.viewpoints, [](const bcf::BcfTopicViewpoint &viewpoint) {
                      return viewpoint.snapshot.has_value();
                    });
                if (firstCamera != topic.viewpoints.end()) {
                  entry.viewpointIndex = static_cast<size_t>(
                      firstCamera - topic.viewpoints.begin());
                }
                entry.topic =
                    std::make_unique<bcf::BcfTopicFolder>(std::move(topic));
                entries.push_back(std::move(entry));
              }
              const size_t first = bcfTopicArchiveEntries_.size();
              bcfTopicArchiveEntries_.reserve(first + entries.size());
              for (auto &entry : entries) {
                bcfTopicArchiveEntries_.push_back(std::move(entry));
              }
              nextBcfTopicArchiveId_ = nextId;
              selectedBcfTopicArchiveIndex_ = static_cast<int>(first);
              showBcfTopicPins(bcfTopicArchiveEntries_[first]);
            };

        ImGui::TextUnformatted("BCF viewpoint file");
        if (focusBimViewpoints) {
          ImGui::SetKeyboardFocusHere();
          ImGui::SetNavCursorVisible(true);
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        const bool confirmBcfPath = ImGui::InputText(
            "##BcfViewpointPath", &bcfViewpointPath_,
            ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
        ScrollBimInputIntoViewOnFocusRequest();
        ShowItemTooltip(bcfViewpointPath_, ImGuiHoveredFlags_ForTooltip);
        const bool hasBcfPath = !TrimAscii(bcfViewpointPath_).empty();
        bool focusImportedViewpoint = false;
        ImGui::BeginDisabled(!hasBcfPath);
        if (confirmBcfPath && hasBcfPath) {
          ImGui::SetKeyboardFocusHere();
          ImGui::SetNavCursorVisible(true);
        }
        if (ImGui::SmallButton("Import BCF")) {
          try {
            const auto path = container::util::pathFromUtf8(bcfViewpointPath_);
            if (auto viewpoint = bcf::LoadVisualizationInfoWithMarkup(path)) {
              if (viewpoint->snapshot.label.empty()) {
                viewpoint->snapshot.label =
                    "Imported viewpoint " +
                    std::to_string(nextViewpointSnapshotId_++);
              }
              storedViewpoints_.push_back(
                  std::make_unique<bcf::BcfVisualizationInfo>(
                      std::move(*viewpoint)));
              selectedViewpointSnapshotIndex_ =
                  static_cast<int>(storedViewpoints_.size()) - 1;
              focusImportedViewpoint = ImGui::GetCurrentContext()->NavActivateId == ImGui::GetItemID();
              statusMessage_ = "Imported BCF viewpoint: " + bcfViewpointPath_;
            } else {
              statusMessage_ = "Failed to import BCF viewpoint: " + bcfViewpointPath_;
            }
          } catch (const std::filesystem::filesystem_error &) {
            statusMessage_ = "Could not use the BCF import path: " + bcfViewpointPath_;
          }
        }
        sameLineForViewpointButton("Export current BCF");
        if (ImGui::SmallButton("Export current BCF")) {
          saveBcfViewpoint(normalizedCurrentViewpoint(), {});
        }
        ImGui::EndDisabled();
        if (!hasBcfPath) {
          ImGui::TextDisabled("Enter a .bcfv file path to import or export a viewpoint");
        }

        if (ImGui::TreeNode("BCF Topics")) {
          if (ImGui::SmallButton("Merge review archives…")) openBcfArchiveMerge();
          ImGui::InputText("BCF topic folder", &bcfTopicFolderPath_);
          ImGui::InputText("BCF topic archive file", &bcfTopicArchivePath_);
          ImGui::InputText("Topic title", &bcfTopicTitleInput_);
          ImGui::InputText("Topic status", &bcfTopicStatusInput_);
          ImGui::InputText("Topic priority", &bcfTopicPriorityInput_);
          ImGui::InputText("Topic labels", &bcfTopicLabelsInput_);
          ImGui::InputTextMultiline("Topic comment", &bcfTopicCommentInput_,
                                    ImVec2(0.0f, 64.0f));
          auto makeCurrentBcfTopic = [&]() {
            ViewpointSnapshotState snapshot = normalizedCurrentViewpoint();
            snapshot.selectedBimObjectIndex =
                bimInspection.hasSelection ? bimInspection.selectedObjectIndex
                                           : snapshot.selectedBimObjectIndex;
            snapshot.selectedBimGuid = bimInspection.hasSelection
                                           ? bimInspection.guid
                                           : snapshot.selectedBimGuid;
            snapshot.selectedBimType = bimInspection.hasSelection
                                           ? bimInspection.type
                                           : snapshot.selectedBimType;
            snapshot.selectedBimSourceId = bimInspection.hasSelection
                                               ? bimInspection.sourceId
                                               : snapshot.selectedBimSourceId;
            return makeBcfTopicFolder(snapshot, nextBcfTopicArchiveId_);
          };
          if (ImGui::SmallButton("Archive current topic")) {
            bcf::BcfTopicFolder topic = makeCurrentBcfTopic();
            storeBcfTopicArchiveEntries(std::span{&topic, size_t{1}}, {});
            statusMessage_ = "Archived current BCF topic in UI memory";
          }
          ImGui::SameLine();
          const bool hasTopicFolderPath = !bcfTopicFolderPath_.empty();
          if (!hasTopicFolderPath) {
            ImGui::BeginDisabled();
          }
          if (ImGui::SmallButton("Save topic folder")) {
            const std::filesystem::path path{bcfTopicFolderPath_};
            bcf::BcfTopicFolder topic = makeCurrentBcfTopic();
            if (bcf::SaveTopicFolder(topic, path)) {
              storeBcfTopicArchiveEntries(std::span{&topic, size_t{1}}, path);
              statusMessage_ = "Saved BCF topic folder: " + path.string();
            } else {
              statusMessage_ =
                  "Failed to save BCF topic folder: " + path.string();
            }
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Load topic folder")) {
            const std::filesystem::path path{bcfTopicFolderPath_};
            if (auto topic = bcf::LoadTopicFolder(path)) {
              storeBcfTopicArchiveEntries(std::span{&*topic, size_t{1}}, path);
              statusMessage_ = "Loaded BCF topic folder: " + path.string();
            } else {
              statusMessage_ =
                  "Failed to load BCF topic folder: " + path.string();
            }
          }
          if (!hasTopicFolderPath) {
            ImGui::EndDisabled();
          }

          const bool hasTopicArchivePath = !bcfTopicArchivePath_.empty();
          if (!hasTopicArchivePath) {
            ImGui::BeginDisabled();
          }
          if (ImGui::SmallButton("Save topic archive")) {
            const std::filesystem::path path{bcfTopicArchivePath_};
            bcf::BcfTopicFolder topic = makeCurrentBcfTopic();
            if (bcf::SaveBcfArchive(topic, path)) {
              storeBcfTopicArchiveEntries(std::span{&topic, size_t{1}}, path);
              statusMessage_ = "Saved BCF topic archive: " + path.string();
            } else {
              statusMessage_ =
                  "Failed to save BCF topic archive: " + path.string();
            }
          }
          ImGui::SameLine();
          if (ImGui::SmallButton("Load topic archive")) {
            const std::filesystem::path path{bcfTopicArchivePath_};
            std::string error;
            if (auto topics = bcf::LoadBcfProjectArchive(path, &error)) {
              const size_t count = topics->size();
              storeBcfTopicArchiveEntries(*topics, path);
              statusMessage_ = "Loaded " + std::to_string(count) +
                               " BCF topic(s) from " + path.string();
            } else {
              statusMessage_ = "Failed to load BCF archive " + path.string() +
                               " (" + error + ")";
            }
          }
          if (!hasTopicArchivePath) {
            ImGui::EndDisabled();
          }

          if (bcfTopicArchiveEntries_.empty()) {
            selectedBcfTopicArchiveIndex_ = -1;
            ImGui::TextDisabled("No archived BCF topics");
          } else {
            selectedBcfTopicArchiveIndex_ = std::clamp(
                selectedBcfTopicArchiveIndex_, 0,
                static_cast<int>(bcfTopicArchiveEntries_.size()) - 1);
            const BcfTopicArchiveEntryState &selectedTopic =
                bcfTopicArchiveEntries_[static_cast<size_t>(
                    selectedBcfTopicArchiveIndex_)];
            const std::string preview = bcfTopicLabel(selectedTopic);
            if (ImGui::BeginCombo("Archived topic", preview.c_str())) {
              for (size_t i = 0; i < bcfTopicArchiveEntries_.size(); ++i) {
                const BcfTopicArchiveEntryState &entry =
                    bcfTopicArchiveEntries_[i];
                const bool selected =
                    selectedBcfTopicArchiveIndex_ == static_cast<int>(i);
                std::string label = bcfTopicLabel(entry);
                const auto &status = entry.topic->markup.topic.status;
                if (!status.empty()) {
                  label += " [" + status + "]";
                }
                ImGui::PushID(static_cast<int>(entry.id));
                if (ImGui::Selectable(label.c_str(), selected)) {
                  selectedBcfTopicArchiveIndex_ = static_cast<int>(i);
                  showBcfTopicPins(entry);
                }
                if (selected) {
                  ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
              }
              ImGui::EndCombo();
            }
            BcfTopicArchiveEntryState &entry =
                bcfTopicArchiveEntries_[static_cast<size_t>(
                    selectedBcfTopicArchiveIndex_)];
            const auto &markup = entry.topic->markup;
            ImGui::TextWrapped("Topic status: %s",
                               markup.topic.status.empty()
                                   ? "not specified"
                                   : markup.topic.status.c_str());
            ImGui::TextWrapped("Topic priority: %s",
                               markup.topic.priority.empty()
                                   ? "not specified"
                                   : markup.topic.priority.c_str());
            if (!entry.path.empty()) {
              TextWrappedPathValue("Topic path", entry.path);
            }

            if (!markup.comments.empty() && ImGui::TreeNode("Topic comments")) {
              for (const auto &comment : markup.comments) {
                if (!comment.author.empty()) {
                  ImGui::TextDisabled("%s", comment.author.c_str());
                }
                ImGui::TextWrapped("%s", comment.text.c_str());
              }
              ImGui::TreePop();
            }

            ImGui::Checkbox("Include in archive export", &entry.includeInExport);
            if (ImGui::SmallButton("Mark all for export")) {
              for (auto &topicEntry : bcfTopicArchiveEntries_) {
                topicEntry.includeInExport = true;
              }
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear export selection")) {
              for (auto &topicEntry : bcfTopicArchiveEntries_) {
                topicEntry.includeInExport = false;
              }
            }
            const size_t exportCount = static_cast<size_t>(std::ranges::count_if(
                bcfTopicArchiveEntries_, [](const auto &topicEntry) {
                  return topicEntry.includeInExport;
                }));
            ImGui::BeginDisabled(!hasTopicArchivePath || exportCount == 0u);
            if (ImGui::SmallButton("Export selected topics")) {
              std::vector<const bcf::BcfTopicFolder *> topics;
              topics.reserve(exportCount);
              for (const auto &topicEntry : bcfTopicArchiveEntries_) {
                if (topicEntry.includeInExport) {
                  topics.push_back(topicEntry.topic.get());
                }
              }
              const std::filesystem::path path{bcfTopicArchivePath_};
              std::string error;
              if (bcf::SaveBcfProjectArchive(topics, path, &error)) {
                statusMessage_ = "Exported " + std::to_string(topics.size()) +
                                 " BCF topic(s) to " + path.string();
              } else {
                statusMessage_ = "Failed to save BCF archive " + path.string() +
                                 " (" + error + ")";
              }
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("%zu selected", exportCount);

            const auto &viewpoints = entry.topic->viewpoints;
            if (viewpoints.size() > 1u) {
              const auto viewpointLabel = [&](size_t index) {
                const auto &viewpoint = viewpoints[index];
                return viewpoint.snapshot && !viewpoint.snapshot->label.empty()
                           ? viewpoint.snapshot->label
                           : "Viewpoint " + std::to_string(index + 1u);
              };
              const std::string selectedView =
                  viewpointLabel(entry.viewpointIndex);
              if (ImGui::BeginCombo("Topic viewpoint", selectedView.c_str())) {
                for (size_t i = 0; i < viewpoints.size(); ++i) {
                  const bool selected = entry.viewpointIndex == i;
                  ImGui::PushID(static_cast<int>(i));
                  if (ImGui::Selectable(viewpointLabel(i).c_str(), selected)) {
                    entry.viewpointIndex = i;
                    showBcfTopicPins(entry);
                  }
                  if (selected) {
                    ImGui::SetItemDefaultFocus();
                  }
                  ImGui::PopID();
                }
                ImGui::EndCombo();
              }
            }
            const ViewpointSnapshotState *snapshot =
                entry.viewpointIndex < viewpoints.size() &&
                        viewpoints[entry.viewpointIndex].snapshot
                    ? &*viewpoints[entry.viewpointIndex].snapshot
                    : nullptr;
            ImGui::BeginDisabled(snapshot == nullptr);
            if (ImGui::SmallButton("Restore archived topic viewpoint") &&
                snapshot) {
              const bool modelMismatch =
                  ViewpointSnapshotModelMismatch(*snapshot, bimInspection);
              statusMessage_ = modelMismatch
                  ? "Archived BCF viewpoint belongs to a different BIM model or revision"
                  : "Failed to restore archived BCF topic viewpoint";
              const bool restored =
                  !modelMismatch && restoreViewpoint && restoreViewpoint(*snapshot);
              if (restored) {
                showBcfTopicPins(entry);
                statusMessage_ = "Restored archived BCF topic viewpoint";
              }
            }
            ImGui::EndDisabled();
            if (!snapshot) {
              ImGui::TextDisabled(
                  "Camera unavailable for this topic viewpoint");
            }
          }
          ImGui::TextDisabled(
              "BCF topic archive hooks are local file import/export; issue server sync is not connected");
          ImGui::TreePop();
        }

        if (storedViewpoints_.empty()) {
          selectedViewpointSnapshotIndex_ = -1;
          ImGui::TextDisabled("No captured viewpoints");
        } else {
          selectedViewpointSnapshotIndex_ =
              std::clamp(selectedViewpointSnapshotIndex_, 0,
                         static_cast<int>(storedViewpoints_.size()) - 1);
          const std::string preview = ViewpointSnapshotDisplayName(
              storedViewpoints_[static_cast<size_t>(
                  selectedViewpointSnapshotIndex_)]->snapshot,
              static_cast<size_t>(selectedViewpointSnapshotIndex_));
          ImGui::TextUnformatted("Stored viewpoint");
          if (focusImportedViewpoint &&
              (!restoreViewpoint || ViewpointSnapshotModelMismatch(
                  storedViewpoints_[static_cast<size_t>(selectedViewpointSnapshotIndex_)]->snapshot,
                  bimInspection))) {
            ImGui::SetKeyboardFocusHere();
            ImGui::SetNavCursorVisible(true);
          }
          ImGui::SetNextItemWidth(-FLT_MIN);
          if (ImGui::BeginCombo("##StoredViewpoint", preview.c_str())) {
            for (size_t i = 0; i < storedViewpoints_.size(); ++i) {
              const bool selected =
                  static_cast<int>(i) == selectedViewpointSnapshotIndex_;
              const std::string label =
                  ViewpointSnapshotDisplayName(storedViewpoints_[i]->snapshot,
                                               i);
              ImGui::PushID(storedViewpoints_[i].get());
              if (ImGui::Selectable(label.c_str(), selected)) {
                selectedViewpointSnapshotIndex_ = static_cast<int>(i);
              }
              if (selected) {
                ImGui::SetItemDefaultFocus();
              }
              ImGui::PopID();
            }
            ImGui::EndCombo();
          }

          bcf::BcfVisualizationInfo &selectedViewpoint =
              *storedViewpoints_[static_cast<size_t>(selectedViewpointSnapshotIndex_)];
          ViewpointSnapshotState &selectedSnapshot = selectedViewpoint.snapshot;
          const bool modelMismatch =
              ViewpointSnapshotModelMismatch(selectedSnapshot, bimInspection);
          ImGui::TextUnformatted("Viewpoint name");
          ImGui::SetNextItemWidth(-FLT_MIN);
          ImGui::InputText("##ViewpointName", &selectedSnapshot.label);
          if (modelMismatch) {
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.2f, 1.0f),
                               "Snapshot belongs to a different BIM model or revision");
            TextWrappedPathValue("Snapshot source",
                                 selectedSnapshot.bimModelPath);
          }
          ImGui::Text("Camera: %.2f, %.2f, %.2f",
                      selectedSnapshot.camera.position.x,
                      selectedSnapshot.camera.position.y,
                      selectedSnapshot.camera.position.z);
          ImGui::Text("Rotation: %.1f, %.1f",
                      selectedSnapshot.camera.rotationDegrees.x,
                      selectedSnapshot.camera.rotationDegrees.y);
          ImGui::TextWrapped(
              "Selection: %s",
              ViewpointSnapshotSelectionLabel(selectedSnapshot).c_str());
          if (selectedSnapshot.bimFilter.typeFilterEnabled &&
              !selectedSnapshot.bimFilter.type.empty()) {
            ImGui::TextWrapped("Filter: %s",
                               selectedSnapshot.bimFilter.type.c_str());
          }
          if (selectedSnapshot.bimFilter.isolateSelection) {
            ImGui::TextDisabled("Isolate selected");
          }
          if (selectedSnapshot.clippingPlanes &&
              !selectedSnapshot.clippingPlanes->empty()) {
            ImGui::Text("Clipping planes: %zu", selectedSnapshot.clippingPlanes->size());
          } else if (selectedSnapshot.presentation &&
                     (selectedSnapshot.presentation->sectionPlane.enabled ||
                      selectedSnapshot.presentation->boxClip.enabled)) {
            ImGui::TextUnformatted("Clipping: enabled");
          } else if (selectedSnapshot.clippingPlanes || selectedSnapshot.presentation) {
            ImGui::TextUnformatted("Clipping: off");
          } else {
            ImGui::TextDisabled("Clipping: unchanged by this viewpoint");
          }

          const bool canRestore = !modelMismatch && restoreViewpoint;
          if (focusImportedViewpoint && canRestore) {
            ImGui::SetKeyboardFocusHere();
            ImGui::SetNavCursorVisible(true);
          }
          ImGui::BeginDisabled(!canRestore);
          if (ImGui::Button("Restore viewpoint")) {
            statusMessage_ = "Failed to restore viewpoint";
            const bool restored = restoreViewpoint(selectedSnapshot);
            if (restored) {
              clearStandaloneBcfIssuePins();
              auto pins = container::renderer::exportBcfPinsAsIssueOverlayMarkers(
                  selectedViewpoint.markup);
              if (!pins.empty()) {
                bcfIssueOverlayPins_ = std::move(pins);
                activeStandaloneBcfViewpoint_ = &selectedViewpoint;
              }
              statusMessage_ = "Restored " + ViewpointSnapshotDisplayName(
                  selectedSnapshot, static_cast<size_t>(selectedViewpointSnapshotIndex_));
            }
            if (restored && activeStandaloneBcfViewpoint_ == &selectedViewpoint &&
                !bimLayerVisibilityState_.markupLayerVisible) {
              statusMessage_ += ". Enable Issue markers under Layer Visibility.";
            }
          }
          ImGui::EndDisabled();
          sameLineForViewpointButton("Export selected BCF");
          if (!hasBcfPath) {
            ImGui::BeginDisabled();
          }
          if (ImGui::SmallButton("Export selected BCF")) {
            saveBcfViewpoint(selectedSnapshot, selectedViewpoint.markup);
          }
          if (!hasBcfPath) {
            ImGui::EndDisabled();
          }
          sameLineForViewpointButton("Delete viewpoint");
          if (ImGui::SmallButton("Delete viewpoint")) {
            const size_t removedIndex =
                static_cast<size_t>(selectedViewpointSnapshotIndex_);
            const std::string removedName = ViewpointSnapshotDisplayName(
                selectedSnapshot, removedIndex);
            if (activeStandaloneBcfViewpoint_ == &selectedViewpoint) {
              clearStandaloneBcfIssuePins();
            }
            storedViewpoints_.erase(storedViewpoints_.begin() +
                                    selectedViewpointSnapshotIndex_);
            if (storedViewpoints_.empty()) {
              selectedViewpointSnapshotIndex_ = -1;
            } else {
              selectedViewpointSnapshotIndex_ = std::min<int>(
                  selectedViewpointSnapshotIndex_,
                  static_cast<int>(storedViewpoints_.size()) - 1);
            }
            statusMessage_ = "Deleted " + removedName;
          }
        }
        ImGui::TreePop();
      }

      if (!bimInspection.elementTypes.empty() &&
          ImGui::TreeNode("Element Types")) {
        const size_t visibleTypeCount =
            std::min<size_t>(bimInspection.elementTypes.size(), 48u);
        for (size_t i = 0; i < visibleTypeCount; ++i) {
          ImGui::BulletText("%s", bimInspection.elementTypes[i].c_str());
        }
        if (visibleTypeCount < bimInspection.elementTypes.size()) {
          ImGui::TextDisabled("%zu more", bimInspection.elementTypes.size() -
                                              visibleTypeCount);
        }
        ImGui::TreePop();
      }

      ImGui::Separator();
      if (bimInspection.hasSelection) {
        auto drawIndexLine = [](const char *label, uint32_t value) {
          if (value == std::numeric_limits<uint32_t>::max()) {
            ImGui::TextDisabled("%s: n/a", label);
          } else {
            ImGui::Text("%s: %u", label, value);
          }
        };
        auto drawTextLine = [](const char *label, std::string_view value) {
          if (!value.empty()) {
            ImGui::TextWrapped("%s: %.*s", label, static_cast<int>(value.size()), value.data());
          }
        };
        auto drawVec3Line = [](const char *label, const glm::vec3 &value) {
          ImGui::Text("%s: %.3f, %.3f, %.3f", label, value.x, value.y, value.z);
        };
        ImGui::Text("Selected BIM Object: %u",
                    bimInspection.selectedObjectIndex);
        drawTextLine("Name", bimInspection.displayName);
        if (!bimInspection.type.empty()) {
          ImGui::TextWrapped("Type: %s", bimInspection.type.c_str());
        }
        drawTextLine("Object type", bimInspection.objectType);
        if (!bimInspection.guid.empty()) {
          ImGui::TextWrapped("GUID: %s", bimInspection.guid.c_str());
        }
        if (bimInspection.federated)
          drawTextLine("IFC source", ifcSourceLabel(bimInspection.sourceId));
        drawTextLine("Source ID", BimDisplayedSourceId(bimInspection.sourceId));
        drawTextLine("Storey", bimInspection.storeyName);
        drawTextLine("Storey ID", bimInspection.storeyId);
        drawTextLine("Material", bimInspection.materialName);
        drawTextLine("Material category", bimInspection.materialCategory);
        drawTextLine("Discipline", bimInspection.discipline);
        drawTextLine("Phase", bimInspection.phase);
        drawTextLine("Fire rating", bimInspection.fireRating);
        drawTextLine("Load-bearing", bimInspection.loadBearing);
        drawTextLine("Status", bimInspection.status);
        drawTextLine("Geometry", bimInspection.geometryKind);
        drawIndexLine("Source element", bimInspection.sourceElementIndex);
        drawIndexLine("Mesh", bimInspection.meshId);
        drawIndexLine("Source material", bimInspection.sourceMaterialIndex);
        drawIndexLine("Render material", bimInspection.materialIndex);
        drawIndexLine("Semantic type", bimInspection.semanticTypeId);
        ImGui::Text("Transparent: %s",
                    bimInspection.transparent ? "yes" : "no");
        ImGui::Text("Double-sided: %s",
                    bimInspection.doubleSided ? "yes" : "no");
        if (bimInspection.hasSelectionBounds) {
          ImGui::Separator();
          ImGui::TextUnformatted("Bounds");
          drawVec3Line("Min", bimInspection.selectionBoundsMin);
          drawVec3Line("Max", bimInspection.selectionBoundsMax);
          drawVec3Line("Center", bimInspection.selectionBoundsCenter);
          drawVec3Line("Size", bimInspection.selectionBoundsSize);
          ImGui::Text("Radius: %.3f", bimInspection.selectionBoundsRadius);
          ImGui::Text("Floor elevation: %.3f",
                      bimInspection.selectionFloorElevation);
        }
        glm::vec4 color = bimInspection.sourceColor;
        ImGui::BeginDisabled();
        ImGui::ColorEdit4("Source color", &color.x);
        ImGui::EndDisabled();
      } else {
        ImGui::TextDisabled("No BIM selection");
      }
      ImGui::TreePop();
    }
  }

  ImGui::Separator();
  sectionAnchor(ControlsSection::PostProcess);
  ImGui::Text("Post-process");
  auto previewGrade = renderSetupState_.previewGrade;
  auto& grade = previewGrade ? *previewGrade : displayGrade_;
  if (previewGrade) ImGui::TextDisabled("Deactivate the render setup to edit color grading.");
  ImGui::BeginDisabled(previewGrade.has_value());
  int toneMapper = static_cast<int>(grade.toneMapper);
  static constexpr const char *kToneMapperLabels[] = {
      "ACES", "Reinhard", "Clipping", "Filmic", "Uncharted 2", "AgX", "Khronos PBR Neutral"};
  if (ImGui::Combo("Tone Mapping", &toneMapper, kToneMapperLabels,
                   IM_ARRAYSIZE(kToneMapperLabels))) {
    grade.toneMapper = static_cast<container::renderer::ToneMapper>(toneMapper);
  }
  ImGui::SliderFloat("Saturation", &grade.saturation, 0.0f, 2.0f, "%.2f",
                     ImGuiSliderFlags_AlwaysClamp);
  ImGui::SliderFloat("Contrast", &grade.contrast, 0.5f, 2.0f, "%.2f",
                     ImGuiSliderFlags_AlwaysClamp);
  ImGui::EndDisabled();
  if (ImGui::TreeNode("Color Grading")) {
    ImGui::BeginDisabled(previewGrade.has_value());
    ImGui::SliderFloat("White Balance (K)", &grade.temperatureKelvin, 2000.0f,
                       15000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat("Tint (Duv)", &grade.tintDuv, -0.025f, 0.025f, "%.4f",
                       ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat("Vibrance", &grade.vibrance, -1.0f, 1.0f, "%.2f",
                       ImGuiSliderFlags_AlwaysClamp);
    ImGui::ColorEdit3("Shadow Tone", grade.shadowTone.data());
    ImGui::ColorEdit3("Highlight Tone", grade.highlightTone.data());
    if (ImGui::Button("Reset Color Grading")) {
      const auto toneMapper = grade.toneMapper;
      grade = {};
      grade.toneMapper = toneMapper;
    }
    ImGui::InputText("Preset file", &displayGradePath_);
    const bool saveGrade = ImGui::Button("Save Preset##DisplayGrade");
    ImGui::SameLine();
    const bool loadGrade = ImGui::Button("Load Preset##DisplayGrade");
    if (saveGrade || loadGrade) {
      try {
        const auto path = container::util::pathFromUtf8(displayGradePath_);
        if (saveGrade) container::renderer::saveDisplayGrade(path, grade);
        else grade = container::renderer::loadDisplayGrade(path);
        displayGradeMessage_ = saveGrade ? "Preset saved." : "Preset loaded.";
      } catch (const std::exception &error) {
        displayGradeMessage_ = error.what();
      }
    }
    if (!displayGradeMessage_.empty())
      ImGui::TextWrapped("%s", displayGradeMessage_.c_str());
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  int exposureMode =
      exposureSettings_.mode == container::gpu::kExposureModeAuto ? 1 : 0;
  static constexpr const char *kExposureModeLabels[] = {"Manual", "Auto"};
  if (ImGui::Combo("Exposure Mode", &exposureMode, kExposureModeLabels,
                   IM_ARRAYSIZE(kExposureModeLabels))) {
    exposureSettings_.mode = exposureMode == 1
                                 ? container::gpu::kExposureModeAuto
                                 : container::gpu::kExposureModeManual;
  }
  ImGui::SliderFloat("Exposure", &exposureSettings_.manualExposure, 0.0f, 4.0f,
                     "%.3f");
  if (exposureSettings_.mode == container::gpu::kExposureModeAuto) {
    ImGui::SliderFloat("Target Luminance", &exposureSettings_.targetLuminance,
                       0.01f, 2.0f, "%.3f");
    ImGui::SliderFloat("Min Exposure", &exposureSettings_.minExposure, 0.0f,
                       4.0f, "%.3f");
    ImGui::SliderFloat("Max Exposure", &exposureSettings_.maxExposure, 0.0f,
                       16.0f, "%.3f");
    exposureSettings_.maxExposure =
        std::max(exposureSettings_.maxExposure, exposureSettings_.minExposure);
    ImGui::SliderFloat("Adaptation Rate", &exposureSettings_.adaptationRate,
                       0.0f, 10.0f, "%.2f");
    ImGui::SliderFloat("Low Percentile",
                       &exposureSettings_.meteringLowPercentile, 0.0f, 0.99f,
                       "%.2f");
    ImGui::SliderFloat(
        "High Percentile", &exposureSettings_.meteringHighPercentile,
        exposureSettings_.meteringLowPercentile + 0.01f, 1.0f, "%.2f");
    exposureSettings_.meteringHighPercentile =
        std::max(exposureSettings_.meteringHighPercentile,
                 exposureSettings_.meteringLowPercentile + 0.01f);
  }
  if (ImGui::TreeNode("Temporal anti-aliasing")) {
    using renderer::UpscaleBackend;
    using renderer::UpscaleMode;
    int mode = static_cast<int>(upscaling_.mode);
    if (mode != 0 && upscaling_.backend == UpscaleBackend::Dlss) mode += 3;
    if (ImGui::Combo("Raster reconstruction", &mode,
                    "Native\0FSR Quality\0FSR Balanced\0FSR Performance\0"
                    "DLSS Quality\0DLSS Balanced\0DLSS Performance\0"))
      upscaling_ = {mode > 3 ? UpscaleBackend::Dlss : UpscaleBackend::Fsr,
                    static_cast<UpscaleMode>(mode > 3 ? mode - 3 : mode)};
    if (!upscalingStatus_.empty()) ImGui::TextWrapped("%s", upscalingStatus_.c_str());
    ImGui::BeginDisabled(msaaSamples_ != 1u || activeUpscaler_.has_value());
    ImGui::Checkbox("Enable TAA", &temporalSettings_.enabled);
    ImGui::EndDisabled();
    if (msaaSamples_ != 1u)
      ImGui::TextDisabled("Select MSAA 1x to enable TAA.");
    ImGui::SliderFloat("History weight", &temporalSettings_.historyWeight, 0.0f,
                       0.98f);
    ImGui::SliderFloat("Variance clipping", &temporalSettings_.varianceGamma,
                       0.5f, 4.0f);
    ImGui::SliderFloat("Depth tolerance (world units)",
                       &temporalSettings_.depthAbsoluteTolerance, 0.0f, 0.1f,
                       "%.4f");
    ImGui::SliderFloat("Relative depth tolerance",
                       &temporalSettings_.depthRelativeTolerance, 0.0f, 0.05f,
                       "%.4f");
    ImGui::Text("Submitted frame %llu, epoch %u",
                static_cast<unsigned long long>(temporalFrame_),
                temporalEpoch_);
    ImGui::Text("Image payload: %.1f MiB",
                double(temporalBytes_) / (1024.0 * 1024.0));
    ImGui::Text("Effective AA: %s; raster/history %ux%u",
                activeUpscaler_ ? (*activeUpscaler_ == UpscaleBackend::Dlss ? "DLSS SR" : "FSR") :
                    (temporalSettings_.enabled ? "TAA (1x)" : "MSAA / native raster"),
                temporalExtent_.x, temporalExtent_.y);
    ImGui::Text("Allocated images: %.1f MiB; resolve GPU %.3f ms",
                double(temporalAllocatedBytes_) / (1024.0 * 1024.0),
                temporalResolveGpuMs_);
    ImGui::TextWrapped("Last reset: %s", temporalResetReason_.c_str());
    ImGui::TextWrapped("Transparent and emissive pixels use current color. TAA "
                       "runs before exposure, bloom and tone mapping.");
    ImGui::TextDisabled(
        "GPU times: TemporalVelocity / TemporalResolve in renderer telemetry.");
    if (ImGui::Button("Reset temporal history"))
      temporalResetRequested_ = true;
    ImGui::TreePop();
  }
  if (ImGui::TreeNode("Vulkan runtime capture")) {
    ImGui::TextWrapped("%s", gfxCaptureStatus_.c_str());
    ImGui::TextDisabled("Capture must be armed before instance creation.");
    ImGui::TreePop();
  }
  if (sectionAnchor(ControlsSection::Ddgi)) ImGui::SetNextItemOpen(true);
  drawDdgiControls();
  ImGui::Text("Bloom");
  ImGui::Checkbox("Bloom Enabled", &bloomEnabled_);
  if (bloomEnabled_) {
    ImGui::SliderFloat("Bloom Threshold", &bloomThreshold_, 0.0f, 5.0f);
    ImGui::SliderFloat("Bloom Knee", &bloomKnee_, 0.0f, 1.0f);
    ImGui::SliderFloat("Bloom Intensity", &bloomIntensity_, 0.0f, 2.0f);
    ImGui::SliderFloat("Bloom Radius", &bloomRadius_, 0.1f, 3.0f);
  }

  if (sectionAnchor(ControlsSection::Shadows)) ImGui::SetNextItemOpen(true);
  if (ImGui::TreeNode("Shadows")) {
    ImGui::TextWrapped("Ray queries: %s", rayShadowStatus_.c_str());
    ImGui::BeginDisabled(!rayShadowSupported_);
    int rayMode = static_cast<int>(rayShadowSettings_.mode);
    if (ImGui::Combo("Shadow visibility", &rayMode,
                     "Raster\0Ray hard\0Ray soft\0"))
      rayShadowSettings_.mode =
          static_cast<container::renderer::RayShadowMode>(rayMode);
    int raySamples = static_cast<int>(rayShadowSettings_.areaSamples);
    if (ImGui::SliderInt("Emitter rays", &raySamples, 1, 32))
      rayShadowSettings_.areaSamples = uint32_t(raySamples);
    int rayBudget = static_cast<int>(rayShadowSettings_.localLightBudget);
    if (ImGui::SliderInt("Traced local lights", &rayBudget, 0, 8))
      rayShadowSettings_.localLightBudget = uint32_t(rayBudget);
    ImGui::Checkbox("Denoise ray soft shadows", &rayShadowSettings_.denoise);
    int rayDebug = static_cast<int>(rayShadowSettings_.debugLayer);
    if (ImGui::SliderInt("Ray shadow debug view", &rayDebug, 0, 10))
      rayShadowSettings_.debugLayer = uint32_t(rayDebug);
    ImGui::TextDisabled(
        "Views: 0 shaded, 1 directional, 2-5 point/spot, 6-9 area, 10 budget.");
    ImGui::TextDisabled(
        "Budget RGB: emitter samples / 32, local lights / 8, directional.");
    ImGui::EndDisabled();
    ImGui::Text("Directional shadow atlas: %u x %u",
                container::gpu::kShadowMapResolution,
                container::gpu::kShadowMapResolution);
    ImGui::Text("Local shadow atlas: %u x %u",
                container::gpu::kLocalShadowMapResolution,
                container::gpu::kLocalShadowMapResolution);
    ImGui::SliderFloat("Normal Bias Min Texels",
                       &shadowSettings_.normalBiasMinTexels, 0.0f, 8.0f,
                       "%.2f");
    ImGui::SliderFloat("Normal Bias Max Texels",
                       &shadowSettings_.normalBiasMaxTexels, 0.0f, 12.0f,
                       "%.2f");
    shadowSettings_.normalBiasMaxTexels =
        std::max(shadowSettings_.normalBiasMaxTexels,
                 shadowSettings_.normalBiasMinTexels);
    ImGui::SliderFloat("Slope Bias Scale", &shadowSettings_.slopeBiasScale,
                       0.0f, 0.01f, "%.5f");
    ImGui::SliderFloat("Receiver Bias Scale",
                       &shadowSettings_.receiverPlaneBiasScale, 0.0f, 4.0f,
                       "%.2f");
    ImGui::SliderFloat("Filter Radius Texels",
                       &shadowSettings_.filterRadiusTexels, 0.25f, 3.0f,
                       "%.2f");
    ImGui::Checkbox("Directional PCSS",
                    &shadowSettings_.directionalPcssEnabled);
    if (shadowSettings_.directionalPcssEnabled) {
      ImGui::SliderFloat("Sun Radius Degrees",
                         &shadowSettings_.directionalPcssLightRadiusDegrees,
                         0.0f, 3.0f, "%.2f");
      ImGui::SliderFloat(
          "Blocker Search Texels",
          &shadowSettings_.directionalPcssBlockerSearchRadiusTexels, 1.0f,
          32.0f, "%.1f");
      ImGui::SliderFloat("Max PCSS Filter Texels",
                         &shadowSettings_.directionalPcssMaxFilterRadiusTexels,
                         shadowSettings_.filterRadiusTexels, 32.0f, "%.1f");
      shadowSettings_.directionalPcssMaxFilterRadiusTexels =
          std::max(shadowSettings_.directionalPcssMaxFilterRadiusTexels,
                   shadowSettings_.filterRadiusTexels);
    }
    ImGui::Checkbox("Directional contact shadows",
                    &shadowSettings_.directionalContactVisibility);
    if (shadowSettings_.directionalContactVisibility) {
      ImGui::SliderFloat("Contact Max Distance",
                         &shadowSettings_.directionalContactMaxDistance,
                         0.0f, 0.75f, "%.2f");
      ImGui::SliderFloat("Contact Thickness",
                         &shadowSettings_.directionalContactThickness, 0.0f,
                         0.25f, "%.3f");
      shadowSettings_.directionalContactThickness =
          std::min(shadowSettings_.directionalContactThickness,
                   shadowSettings_.directionalContactMaxDistance);
      ImGui::SliderFloat("Contact Fade Distance",
                         &shadowSettings_.directionalContactFadeDistance,
                         0.0f, 0.75f, "%.2f");
      shadowSettings_.directionalContactFadeDistance =
          std::clamp(shadowSettings_.directionalContactFadeDistance,
                     shadowSettings_.directionalContactThickness,
                     shadowSettings_.directionalContactMaxDistance);
    }
    ImGui::SliderFloat("Cascade Blend", &shadowSettings_.cascadeBlendFraction,
                       0.0f, 0.45f, "%.2f");
    ImGui::SliderFloat("Constant Depth Bias",
                       &shadowSettings_.constantDepthBias, 0.0f, 0.005f,
                       "%.5f");
    ImGui::SliderFloat("Max Depth Bias", &shadowSettings_.maxDepthBias, 0.0f,
                       0.02f, "%.5f");
    ImGui::SliderFloat("Raster Constant Bias",
                       &shadowSettings_.rasterConstantBias, -16.0f, 0.0f,
                       "%.2f");
    ImGui::SliderFloat("Raster Slope Bias", &shadowSettings_.rasterSlopeBias,
                       -8.0f, 0.0f, "%.2f");
    ImGui::Checkbox("Local contact visibility",
                    &shadowSettings_.localContactVisibility);
    int areaQuality = static_cast<int>(shadowSettings_.areaShadowQuality);
    if (ImGui::Combo("Area shadow quality", &areaQuality,
                     "Fixed origins\0Fast (16 taps)\0Balanced (32 taps)\0High "
                     "(64 taps)\0"))
      shadowSettings_.areaShadowQuality = static_cast<uint32_t>(areaQuality);
    int localShadowPointBudget =
        static_cast<int>(lightingSettings_.localShadowPointBudget);
    if (ImGui::SliderInt("Shadowed Point Light Budget",
                         &localShadowPointBudget, 0, 4)) {
      lightingSettings_.localShadowPointBudget =
          static_cast<uint32_t>(std::max(localShadowPointBudget, 0));
    }
    int localShadowLayerBudget =
        static_cast<int>(lightingSettings_.localShadowLayerBudget);
    if (ImGui::SliderInt(
            "Local Shadow Layer Budget", &localShadowLayerBudget, 0,
            static_cast<int>(container::gpu::kMaxShadowedLocalLightLayers))) {
      lightingSettings_.localShadowLayerBudget = static_cast<uint32_t>(
          std::clamp(localShadowLayerBudget, 0,
                     static_cast<int>(
                         container::gpu::kMaxShadowedLocalLightLayers)));
    }
    ImGui::TreePop();
  }

  if (sectionAnchor(ControlsSection::VolumetricFog)) ImGui::SetNextItemOpen(true);
  if (ImGui::TreeNode("Volumetric Fog")) {
    using container::renderer::VolumetricFogMode;
    using container::renderer::VolumetricFogSettings;
    int fogMode = static_cast<int>(volumetricFogSettings_.mode);
    if (ImGui::Combo("Fog mode", &fogMode,
                     "Off\0Low\0High\0Transmittance\0Scattering\0Froxel grid\0"))
      volumetricFogSettings_.mode = static_cast<VolumetricFogMode>(fogMode);
    if (volumetricFogSettings_.mode != VolumetricFogMode::Off) {
      constexpr auto kLogSlider = ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic;
      ImGui::SliderFloat("Extinction (per unit)", &volumetricFogSettings_.density,
                         0.0f, VolumetricFogSettings::kMaxDensity, "%.4f", kLogSlider);
      ImGui::SliderFloat("Scattering albedo", &volumetricFogSettings_.albedo,
                         0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      ImGui::SliderFloat("Anisotropy", &volumetricFogSettings_.anisotropy,
                         VolumetricFogSettings::kMinAnisotropy,
                         VolumetricFogSettings::kMaxAnisotropy, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      ImGui::SliderFloat("Distance (scene units)", &volumetricFogSettings_.distance,
                         VolumetricFogSettings::kMinDistance,
                         VolumetricFogSettings::kMaxDistance, "%.1f", kLogSlider);
    }
    if (!volumetricFogStatus_.empty())
      ImGui::TextWrapped("%s", volumetricFogStatus_.c_str());
    ImGui::TreePop();
  }

  if (sectionAnchor(ControlsSection::Transforms)) ImGui::SetNextItemOpen(true);
  TransformControls editableCameraTransform = cameraTransform;
  if (DrawTransformControls("Camera", editableCameraTransform, false)) {
    applyCameraTransform(editableCameraTransform);
  }

  TransformControls editableSceneTransform = sceneTransform;
  if (requestedSection == ControlsSection::Transforms) ImGui::SetNextItemOpen(true);
  if (DrawTransformControls("Scene", editableSceneTransform, true, 0.05f,
                            &sceneEditGesture_, &nextSceneEditGesture_,
                            &sceneEditGestureActive_)) {
    applySceneTransform(editableSceneTransform);
  }

  if (sectionAnchor(ControlsSection::Lighting)) ImGui::SetNextItemOpen(true);
  if (ImGui::TreeNode("Lights")) {
    ImGui::Text("Editable lights");
    lightEditControls_.drawAddButtons();

    const auto selectedEditableIt =
        std::ranges::find_if(editableLights, [&](const auto &light) {
          return light.id == selectedEditableLight;
        });
    const char *selectedEditableLabel =
        selectedEditableIt != editableLights.end()
            ? selectedEditableIt->label.c_str()
            : "None";
    if (ImGui::BeginCombo("Selected light", selectedEditableLabel)) {
      if (ImGui::Selectable("None",
                            selectedEditableIt == editableLights.end())) {
        finishLightEditGesture();
        selectEditableLight({});
      }
      for (const EditableLightEntity &light : editableLights) {
        const bool selected = light.id == selectedEditableLight;
        if (ImGui::Selectable(light.label.c_str(), selected)) {
          finishLightEditGesture();
          selectEditableLight(light.id);
        }
        const std::string lightTooltip =
            std::string(container::renderer::editableLightSourceLabel(
                light.source)) +
            " " + container::renderer::editableLightTypeLabel(light.type);
        ShowItemTooltip(lightTooltip);
        if (selected) {
          ImGui::SetItemDefaultFocus();
        }
      }
      ImGui::EndCombo();
    }

    if (selectedEditableIt != editableLights.end()) {
      drawLightEditInspector();
    } else if (editableLights.empty()) {
      ImGui::TextDisabled("No editable lights");
    }

    lightEditControls_.drawReceiverCollections();

    if (ImGui::TreeNode("Lighting Settings")) {
      ImGui::SliderFloat("Directional Intensity",
                         &lightingSettings_.directionalIntensity,
                         rendererLightingSetting(RendererLightingSetting::DirectionalIntensity).minimum,
                         rendererLightingSetting(RendererLightingSetting::DirectionalIntensity).maximum,
                         "%.2f");
      ImGui::SliderFloat("Environment Intensity",
                         &lightingSettings_.environmentIntensity,
                         rendererLightingSetting(RendererLightingSetting::EnvironmentIntensity).minimum,
                         rendererLightingSetting(RendererLightingSetting::EnvironmentIntensity).maximum,
                         "%.2f");
      ImGui::SliderFloat("Bounce Intensity", &lightingSettings_.bounceIntensity,
                         rendererLightingSetting(RendererLightingSetting::BounceIntensity).minimum,
                         rendererLightingSetting(RendererLightingSetting::BounceIntensity).maximum, "%.2f");
      ShowItemTooltip("Artistic fill without traced indirect visibility. "
                      "High values brighten occluded surfaces; use zero to "
                      "inspect direct-light shadows.");
      int areaMode = static_cast<int>(lightingSettings_.areaLightingMode);
      if (ImGui::Combo("Area light integration", &areaMode,
                       "Sampled quadrature\0LTC\0"))
        lightingSettings_.areaLightingMode = static_cast<uint32_t>(areaMode);
      ShowItemTooltip("LTC integrates unoccluded emitter lighting. Shadow "
                      "visibility keeps its selected raster or ray mode.");
      int areaSamples = lightingSettings_.areaLightSampleCount == 9u ? 0 :
                        lightingSettings_.areaLightSampleCount == 64u ? 2 : 1;
      if (ImGui::Combo("Sampled area quality", &areaSamples,
                       "Fast (9 samples)\0Baseline (25 samples)\0High (64 samples)\0")) {
        static constexpr uint32_t counts[]{9u, 25u, 64u};
        lightingSettings_.areaLightSampleCount = counts[areaSamples];
      }
      ShowItemTooltip("Quadrature quality for sampled lighting and LTC "
                      "fallback cases; independent of shadow sample quality.");
      ImGui::Checkbox("Emitter geometry at authored size",
                      &lightingSettings_.areaEmitterDebug);
      ShowItemTooltip("Show rectangle or disk outlines and their emission "
                      "direction in the light overlay.");
      if (lightingSettings_.areaLightingMode != 0u &&
          lightingData.areaLightingMode == 0u)
        ImGui::TextDisabled("LTC tables unavailable; using sampled lighting.");
      if (!ltcStatus_.empty())
        ImGui::TextWrapped("%s", ltcStatus_.c_str());
      ImGui::TreePop();
    }

    if (ImGui::TreeNode("Light Runtime Stats")) {
      ImGui::BulletText("Submitted lights: %u",
                        lightCullingStats_.submittedLights);
      ImGui::BulletText("Active clusters: %u / %u",
                        lightCullingStats_.activeClusters,
                        lightCullingStats_.totalClusters);
      ImGui::BulletText("Max lights per cluster: %u",
                        lightCullingStats_.maxLightsPerCluster);
      ImGui::BulletText("Dropped light refs: %u",
                        lightCullingStats_.droppedLightReferences);
      if (lightCullingStats_.droppedLightReferences > 0u ||
          lightCullingStats_.maxLightsPerCluster >=
              container::gpu::kMaxLightsPerTile) {
        ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.32f, 1.0f),
                           "Cluster saturated: reduce imported/manual light "
                           "ranges.");
      }
      ImGui::BulletText("Cluster cull GPU: %.3f ms",
                        lightCullingStats_.clusterCullMs);
      ImGui::BulletText("Clustered lighting GPU: %.3f ms",
                        lightCullingStats_.clusteredLightingMs);

      ImGui::Separator();
      ImGui::Text("Directional");
      ImGui::BulletText("Position: (%.2f, %.2f, %.2f)",
                        directionalLightPosition.x, directionalLightPosition.y,
                        directionalLightPosition.z);
      ImGui::BulletText("Direction: (%.2f, %.2f, %.2f)",
                        lightingData.directionalDirection.x,
                        lightingData.directionalDirection.y,
                        lightingData.directionalDirection.z);

      const uint32_t submittedPointLightCount = static_cast<uint32_t>(
          std::min<size_t>(pointLights.size(), UINT32_MAX));
      const uint32_t visiblePointLightCount =
          std::min(submittedPointLightCount, kMaxDeferredPointLights);
      ImGui::Text("Point lights: %u submitted, %u uploaded",
                  submittedPointLightCount, lightingData.pointLightCount);
      if (submittedPointLightCount > visiblePointLightCount) {
        ImGui::Text("Showing first %u SSBO lights", visiblePointLightCount);
      }
      for (uint32_t i = 0; i < visiblePointLightCount; ++i) {
        const auto &light = pointLights[i];
        ImGui::Separator();
        ImGui::Text("Point Light %u", i);
        ImGui::BulletText("Position: (%.2f, %.2f, %.2f)",
                          light.positionRadius.x, light.positionRadius.y,
                          light.positionRadius.z);
        ImGui::BulletText("Radius: %.2f", light.positionRadius.w);
      }
      ImGui::TreePop();
    }
    ImGui::TreePop();
  }

  if (sectionAnchor(ControlsSection::Selection)) {
    if (const auto* selected = sceneGraph.getNode(selectedMeshNode)) {
      // The mesh picker precedes this tree, so open its own existing ID rather
      // than leaving next-item state for the picker to consume.
      const char* label = selected->renderable ? "Mesh Transform" : "Node Transform";
      ImGui::GetStateStorage()->SetInt(ImGui::GetID(label), 1);
    }
  }
  drawSceneNodeControls(sceneGraph, selectedMeshNode, meshTransform,
                        selectMeshNode, applyMeshTransform);
  xmp.drawSelection(sceneGraph, selectedMeshNode, bimInspection.hasSelection);
  sectionAnchor(ControlsSection::Material);
  drawMaterialInspector(gltfSource.archiveImages);

  if (!environmentStatus_.empty()) {
    ImGui::Separator();
    ImGui::Text("Environment");
    const std::string environmentText = WrapLongPathForImGui(environmentStatus_);
    ImGui::TextWrapped("%s", environmentText.c_str());
    ImGui::InputText("HDR file (.exr or .hdr)", &environmentPathInput_);
    ImGui::BeginDisabled(environmentLoading_ || environmentPathInput_.empty());
    if (ImGui::Button("Load Environment"))
      pendingEnvironmentPath_ = environmentPathInput_;
    ImGui::EndDisabled();
    auto& environment = lightingSettings_.environment;
    ImGui::SliderFloat("Rotation", &environment.yawDegrees,
                       rendererLightingSetting(RendererLightingSetting::EnvironmentYaw).minimum,
                       rendererLightingSetting(RendererLightingSetting::EnvironmentYaw).maximum, "%.0f deg",
                       ImGuiSliderFlags_AlwaysClamp);
    ImGui::Checkbox("Solid Background", &environment.solidBackground);
    if (environment.solidBackground)
      ImGui::ColorEdit3("Background Color", environment.backgroundColor.data());
    else
      ImGui::SliderFloat("Background Blur", &environment.backgroundBlur, 0.0f, 1.0f, "%.2f",
                         ImGuiSliderFlags_AlwaysClamp);
    ImGui::TextDisabled("Background settings affect the visible sky only.");
    if (ImGui::TreeNode("Procedural Sky")) {
      ImGui::BeginDisabled(environmentLoading_);
      if (ImGui::Button("Use Authored Sky"))
        pendingAuthoredSky_ = true;
      ImGui::EndDisabled();
      using container::renderer::SkyMode;
      int mode = static_cast<int>(skyDraft_.mode) - 1;
      if (ImGui::Combo("Sky Type", &mode, "Plain\0Gradient\0Atmosphere\0"))
        skyDraft_.mode = static_cast<SkyMode>(mode + 1);
      if (skyDraft_.mode != SkyMode::Atmosphere)
        ImGui::ColorEdit3(skyDraft_.mode == SkyMode::Gradient ? "Horizon" : "Sky Color",
                         skyDraft_.horizon.data());
      if (skyDraft_.mode == SkyMode::Gradient) {
        ImGui::ColorEdit3("Zenith", skyDraft_.zenith.data());
        ImGui::ColorEdit3("Ground", skyDraft_.ground.data());
        ImGui::SliderFloat("Zenith Curve", &skyDraft_.zenithCurve, 0.001f, 1.0f, "%.3f",
                           ImGuiSliderFlags_AlwaysClamp);
        ImGui::SliderFloat("Ground Curve", &skyDraft_.groundCurve, 0.001f, 1.0f, "%.3f",
                           ImGuiSliderFlags_AlwaysClamp);
      }
      if (skyDraft_.mode == SkyMode::Atmosphere) {
        auto& air = skyDraft_.atmosphere;
        ImGui::Checkbox("Multiple Scattering", &air.multipleScattering);
        ImGui::Checkbox("Sun Lights Scene", &air.lightScene);
        auto& local = air.localSun;
        ImGui::Checkbox("Use Location and Time", &local.enabled);
        if (local.enabled) {
          ImGui::InputFloat("Latitude", &local.latitudeDegrees, 0, 0, "%.4f");
          ImGui::InputFloat("Longitude", &local.longitudeDegrees, 0, 0, "%.4f");
          int date[] = {local.year, local.month, local.day};
          int time[] = {local.hour, local.minute};
          if (ImGui::InputInt3("Local Date (Y/M/D)", date)) {
            local.year = date[0];
            local.month = date[1];
            local.day = date[2];
          }
          if (ImGui::InputInt2("Local Time (H/M)", time)) {
            local.hour = time[0];
            local.minute = time[1];
          }
          ImGui::InputInt("UTC Offset (minutes)", &local.utcOffsetMinutes);
          if (container::renderer::validSolarTime(local)) {
            const auto sun = container::renderer::solarPosition(local);
            ImGui::Text("Sun azimuth %.1f deg, elevation %.1f deg",
                        sun.azimuthDegrees, sun.elevationDegrees);
          } else {
            ImGui::TextDisabled("Enter a valid location, date, time, and UTC offset.");
          }
        } else {
          ImGui::SliderFloat("Sun Azimuth", &air.sunAzimuthDegrees, -180.0f, 180.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
          ImGui::SliderFloat("Sun Elevation", &air.sunElevationDegrees, -90.0f, 90.0f, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
        }
        ImGui::SliderFloat("Observer Height (km)", &air.observerHeightKm, 0.002f,
                           air.atmosphereHeightKm, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::DragFloat("Aerial Scale (m/unit)", &air.aerialMetersPerUnit, 0.1f,
                         0.0f, 1000.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("Zero disables aerial perspective. Use 1 for a metre-scale scene.");
        ImGui::ColorEdit3("Ground Albedo", skyDraft_.ground.data());
        if (ImGui::TreeNode("Atmosphere Parameters")) {
          ImGui::SliderFloat("Solar Irradiance", &air.solarIrradiance, 0.0f, 64.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
          ImGui::SliderFloat("Planet Radius (km)", &air.planetRadiusKm, 1000.0f, 10000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
          ImGui::SliderFloat("Atmosphere Height (km)", &air.atmosphereHeightKm, 40.0f, 200.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
          air.observerHeightKm = std::min(air.observerHeightKm, air.atmosphereHeightKm);
          ImGui::SliderFloat("Rayleigh", &air.rayleighScale, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
          ImGui::SliderFloat("Mie", &air.mieScale, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
          ImGui::SliderFloat("Ozone", &air.ozoneScale, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
          ImGui::TreePop();
        }
      }
      ImGui::BeginDisabled(environmentLoading_ ||
          (skyDraft_.mode == SkyMode::Atmosphere &&
           !container::renderer::validAtmosphere(skyDraft_.atmosphere)));
      if (ImGui::Button("Apply Sky"))
        pendingSky_ = skyDraft_;
      ImGui::EndDisabled();
      if (ImGui::TreeNode("Sky Presets")) {
        ImGui::InputText("Preset file", &skyPresetPath_);
        const bool save = ImGui::Button("Save Preset##Sky");
        ImGui::SameLine();
        const bool load = ImGui::Button("Load Preset##Sky");
        if (save || load) {
          try {
            const auto path = container::util::pathFromUtf8(skyPresetPath_);
            if (save) container::renderer::saveSkyPreset(path, skyDraft_);
            else skyDraft_ = container::renderer::loadSkyPreset(path);
            skyPresetMessage_ = save ? "Preset saved." : "Preset loaded. Select Apply Sky to use it.";
          } catch (const std::exception& error) {
            skyPresetMessage_ = error.what();
          }
        }
        if (!skyPresetMessage_.empty())
          ImGui::TextWrapped("%s", skyPresetMessage_.c_str());
        ImGui::TreePop();
      }
      ImGui::TreePop();
    }
  }

  ImGui::End();

  drawOutputPanels();
}

std::string GuiManager::consumeEnvironmentRequest() {
  return std::exchange(pendingEnvironmentPath_, {});
}

std::optional<container::renderer::SkySettings> GuiManager::consumeSkyRequest() {
  return std::exchange(pendingSky_, std::nullopt);
}

bool GuiManager::consumeAuthoredSkyRequest() {
  return std::exchange(pendingAuthoredSky_, false);
}

void GuiManager::setDdgiState(const container::renderer::DdgiSettings &settings,
                              GuiDdgiRuntimeState runtime) {
  ddgiSettings_ = settings;
  ddgiRuntime_ = std::move(runtime);
  // Keep an unfinished volume edit across frames. Only an explicit Apply or
  // Cancel replaces it; telemetry/settings synchronization must not erase it.
  if (!ddgiVolumeDraftDirty_) {
    if (ddgiSelectedVolume_ > settings.additionalVolumes.size())
      ddgiSelectedVolume_ = 0;
    ddgiVolumeDraft_ = ddgiSelectedVolume_ == 0 ? settings.volume :
        settings.additionalVolumes[ddgiSelectedVolume_ - 1];
    ddgiRaysPerProbeDraft_ = settings.resources.updates.raysPerProbe;
  }
}

bool GuiManager::trySetDdgiSettings(
    const container::renderer::DdgiSettings &settings) {
  try {
    container::renderer::validateDdgiSettings(settings);
    ddgiSettings_ = settings;
    ddgiControlError_.clear();
    return true;
  } catch (const std::invalid_argument &error) {
    ddgiControlError_ = error.what();
    return false;
  }
}

void GuiManager::rejectDdgiSettings(
    const container::renderer::DdgiSettings &retained, std::string error) {
  if (ddgiSettings_.volume != retained.volume ||
      ddgiSettings_.additionalVolumes != retained.additionalVolumes ||
      ddgiSettings_.resources.updates.raysPerProbe !=
          retained.resources.updates.raysPerProbe) {
    ddgiVolumeDraft_ = ddgiSelectedVolume_ == 0 ? ddgiSettings_.volume :
        ddgiSettings_.additionalVolumes[ddgiSelectedVolume_ - 1];
    ddgiRaysPerProbeDraft_ = ddgiSettings_.resources.updates.raysPerProbe;
    ddgiVolumeDraftDirty_ = true;
  }
  ddgiSettings_ = retained;
  if (ddgiSelectedVolume_ > retained.additionalVolumes.size()) {
    ddgiSelectedVolume_ = 0;
    ddgiVolumeDraft_ = retained.volume;
    ddgiVolumeDraftDirty_ = false;
    ddgiRaysPerProbeDraft_ = retained.resources.updates.raysPerProbe;
  }
  ddgiControlError_ = std::move(error);
}

bool GuiManager::requestDdgiSceneFit(uint32_t maxProbes) {
  if (maxProbes < 27) {
    ddgiControlError_ = "Scene fitting needs at least 27 probes (3 per axis).";
    return false;
  }
  pendingDdgiSceneFit_ = maxProbes;
  ddgiControlError_.clear();
  return true;
}

std::optional<uint32_t> GuiManager::consumeDdgiSceneFitRequest() {
  return std::exchange(pendingDdgiSceneFit_, std::nullopt);
}

bool GuiManager::requestDdgiDetailFit(uint32_t maxProbes) {
  if (maxProbes < 27 || ddgiSettings_.additionalVolumes.size() >= 3 || ddgiVolumeDraftDirty_) {
    ddgiControlError_ = "Detail fitting needs at least 27 probes, an available volume slot and no unfinished edit.";
    return false;
  }
  pendingDdgiDetailFit_ = maxProbes;
  ddgiControlError_.clear();
  return true;
}

std::optional<uint32_t> GuiManager::consumeDdgiDetailFitRequest() {
  return std::exchange(pendingDdgiDetailFit_, std::nullopt);
}

std::optional<GuiManager::DdgiPresetAction> GuiManager::consumeDdgiPresetRequest() {
  return std::exchange(pendingDdgiPreset_, std::nullopt);
}

bool GuiManager::selectDdgiVolume(uint32_t index) {
  if (index > ddgiSettings_.additionalVolumes.size())
    return false;
  ddgiSelectedVolume_ = index;
  ddgiVolumeDraft_ = index == 0 ? ddgiSettings_.volume :
      ddgiSettings_.additionalVolumes[index - 1];
  ddgiRaysPerProbeDraft_ = ddgiSettings_.resources.updates.raysPerProbe;
  ddgiVolumeDraftDirty_ = false;
  return true;
}

bool GuiManager::addDdgiDetailVolume() {
  if (ddgiSettings_.additionalVolumes.size() >= 3) {
    ddgiControlError_ = "At most four probe volumes are supported.";
    return false;
  }
  auto candidate = ddgiSettings_;
  auto volume = ddgiSelectedVolume_ == 0 ? candidate.volume :
      candidate.additionalVolumes[ddgiSelectedVolume_ - 1];
  // Start a detail volume centered inside the selected coverage. The user can
  // move its bounds before applying finer room coverage.
  const glm::vec3 extent = volume.spacing * glm::vec3(volume.counts - glm::uvec3(1));
  volume.origin += extent * .25f;
  volume.spacing *= .5f;
  candidate.additionalVolumes.push_back(volume);
  if (!trySetDdgiSettings(candidate))
    return false;
  return selectDdgiVolume(static_cast<uint32_t>(candidate.additionalVolumes.size()));
}

bool GuiManager::removeDdgiDetailVolume(uint32_t index) {
  if (index == 0 || index > ddgiSettings_.additionalVolumes.size())
    return false;
  auto candidate = ddgiSettings_;
  candidate.additionalVolumes.erase(candidate.additionalVolumes.begin() + index - 1);
  if (!trySetDdgiSettings(candidate))
    return false;
  return selectDdgiVolume(0);
}

void GuiManager::acceptDdgiSceneFit(
    const container::renderer::DdgiSettings &settings, std::string status) {
  ddgiSettings_ = settings;
  ddgiSelectedVolume_ = 0;
  ddgiVolumeDraft_ = settings.volume;
  ddgiRaysPerProbeDraft_ = settings.resources.updates.raysPerProbe;
  ddgiVolumeDraftDirty_ = false;
  ddgiControlError_.clear();
  ddgiFitStatus_ = std::move(status);
}

void GuiManager::drawDdgiRoomPlanControls() {
  if (!ImGui::TreeNode("BIM room detail volume plan"))
    return;
  using Action = DdgiRoomPlanRequest::Action;
  using RoomStatus = container::renderer::DdgiBimRoomCoverage::Status;
  const auto& state = ddgiRoomPlanUi_;
  ImGui::InputScalar("Maximum probes per new volume", ImGuiDataType_U32, &ddgiRoomPlanProbeBudget_);
  ImGui::BeginDisabled(!state.modelAvailable || state.running || ddgiVolumeDraftDirty_ ||
                      ddgiRoomPlanProbeBudget_ < 27 || ddgiRoomPlanProbeBudget_ > 65536);
  if (ImGui::Button("Preview room plan"))
    ddgiRoomPlanRequest_ = {Action::Preview, ddgiRoomPlanProbeBudget_};
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(!state.canApply || ddgiVolumeDraftDirty_);
  if (ImGui::Button("Apply room plan"))
    ddgiRoomPlanRequest_ = {Action::Apply};
  ImGui::EndDisabled();
  if (state.running || state.result) {
    ImGui::SameLine();
    if (ImGui::Button(state.running ? "Cancel planning" : "Discard plan"))
      ddgiRoomPlanRequest_ = {Action::Discard};
  }
  if (!state.modelAvailable)
    ImGui::TextDisabled("Open a BIM model with room or space definitions.");
  if (!state.diagnostic.empty())
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
  if (const auto* plan = state.result.get()) {
    const auto covered = std::ranges::count_if(plan->rooms, [](const auto& room) {
      return room.status == RoomStatus::CoveredExisting || room.status == RoomStatus::CoveredPlanned;
    });
    ImGui::Text("%zu of %zu rooms inside a detail volume's full blend region",
                size_t(covered), plan->rooms.size());
    ImGui::Text("Shared probes %u to %u, payload %.2f to %.2f MiB",
                plan->baseProbeCount, plan->totalProbeCount, double(plan->basePayloadBytes) / 1048576.,
                double(plan->payloadBytes) / 1048576.);
    if (plan->framesPerProbeCycle)
      ImGui::Text("At least %llu update frames for one full probe sweep",
                  static_cast<unsigned long long>(plan->framesPerProbeCycle));
    for (const auto& volume : plan->volumes) {
      const auto& desc = plan->settings.additionalVolumes.at(volume.volumeIndex - 1);
      const auto band = desc.spacing * plan->settings.volumeBlendCells;
      const auto boundsOverlap = [&](const auto& grid) {
        const auto maximum = grid.origin + grid.spacing * glm::vec3(grid.counts - 1u);
        return glm::all(glm::lessThan(glm::max(volume.boundsMin, grid.origin),
                                     glm::min(volume.boundsMax, maximum)));
      };
      size_t overlap = boundsOverlap(plan->settings.volume);
      for (size_t index = 0; index < plan->settings.additionalVolumes.size(); ++index)
        if (index + 1 != volume.volumeIndex && boundsOverlap(plan->settings.additionalVolumes[index]))
          ++overlap;
      ImGui::TextWrapped("Detail %u, %u probes, %.3g world-unit spacing, %.3g blend band, overlaps %zu grids",
                         volume.volumeIndex, volume.probeCount, double(desc.spacing.x), double(band.x), overlap);
      ImGui::TextDisabled("Bounds (%.3g, %.3g, %.3g) to (%.3g, %.3g, %.3g)",
                          double(volume.boundsMin.x), double(volume.boundsMin.y), double(volume.boundsMin.z),
                          double(volume.boundsMax.x), double(volume.boundsMax.y), double(volume.boundsMax.z));
    }
    if (ImGui::BeginTable("DdgiRoomPlanCoverage", 3,
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8))) {
      ImGui::TableSetupColumn("Room");
      ImGui::TableSetupColumn("Storey");
      ImGui::TableSetupColumn("Coverage");
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(plan->rooms.size()));
      while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
          const auto& room = plan->rooms[row];
          ImGui::TableNextRow();
          ImGui::TableSetColumnIndex(0);
          ImGui::TextUnformatted(room.label.empty() ? room.identity.c_str() : room.label.c_str());
          ImGui::SetItemTooltip("%s", room.identity.c_str());
          ImGui::TableSetColumnIndex(1);
          ImGui::TextUnformatted(room.storey.c_str());
          ImGui::TableSetColumnIndex(2);
          if (room.volumeIndex)
            ImGui::Text("Covered by detail %u", *room.volumeIndex);
          else
            ImGui::TextUnformatted(room.reason.c_str());
          if (!room.reason.empty()) ImGui::SetItemTooltip("%s", room.reason.c_str());
        }
      }
      ImGui::EndTable();
    }
  }
  ImGui::TreePop();
}

void GuiManager::drawDdgiControls() {
  if (!ImGui::TreeNode("Probe global illumination (DDGI)"))
    return;

  ImGui::TextWrapped("%s", ddgiRuntime_.status.c_str());
  ImGui::Text("GI contribution: %s",
              ddgiRuntime_.active ? "active" : "inactive");
  ImGui::BeginDisabled(!ddgiRuntime_.supported);
  auto candidate = ddgiSettings_;
  bool changed = ImGui::Checkbox("Enable probe GI", &candidate.enabled);
  changed |= ImGui::Checkbox("Pause probe updates", &candidate.paused);
  changed |= ImGui::Checkbox("Transmit light through thin glass", &candidate.thinGlassTransmission);
  changed |= ImGui::Checkbox("Refract rough and solid glass", &candidate.dielectricTransmission);
  changed |= ImGui::Checkbox("Scroll scene volume with camera", &candidate.cameraFollow);
  changed |= ImGui::Checkbox("Asynchronous probe updates", &candidate.asyncCompute);
  changed |= ImGui::DragFloat("GI intensity", &candidate.intensity, .01f, 0.f,
                              container::renderer::kMaxDdgiIntensity, "%.3f");
  changed |= ImGui::InputScalar("Probes per frame", ImGuiDataType_U32,
                                &candidate.resources.updates.maxProbesPerFrame);
  changed |= ImGui::InputScalar("Rays per frame", ImGuiDataType_U32,
                                &candidate.resources.updates.maxRaysPerFrame);
  ImGui::TextWrapped("Pausing retains the current lighting and frame budgets. "
                     "A zero budget also pauses updates; each probe requires "
                     "a complete ray set.");

  if (ImGui::TreeNode("Probe tracing and blending")) {
    const bool distanceChanged = ImGui::DragFloat(
        "Maximum trace distance", &candidate.maxDistance, .05f, .001f,
        container::renderer::kMaxDdgiTraceDistance, "%.3f");
    changed |= distanceChanged;
    if (distanceChanged && candidate.maxDistance > 0.f) {
      candidate.normalBias =
          std::min(candidate.normalBias, candidate.maxDistance);
      candidate.viewBias = std::min(candidate.viewBias, candidate.maxDistance);
      candidate.visibilityBias =
          std::min(candidate.visibilityBias, candidate.maxDistance);
    }
    changed |= ImGui::SliderFloat("Probe hysteresis", &candidate.hysteresis,
                                  0.f, .99f, "%.3f");
    changed |= ImGui::DragFloat("Normal bias", &candidate.normalBias, .001f,
                                0.f, candidate.maxDistance, "%.4f");
    changed |= ImGui::DragFloat("View bias", &candidate.viewBias, .001f, 0.f,
                                candidate.maxDistance, "%.4f");
    changed |= ImGui::DragFloat("Visibility bias", &candidate.visibilityBias,
                                .001f, 0.f, candidate.maxDistance, "%.4f");
    ImGui::TextDisabled("Distances and biases use scene world units.");
    ImGui::TreePop();
  }

  int debugView = static_cast<int>(candidate.debugView);
  if (ImGui::Combo(
          "Probe visualization", &debugView,
          "Off\0Irradiance\0Visibility\0Classification\0Relocation\0Visibility spread\0")) {
    candidate.debugView =
        static_cast<container::renderer::DdgiDebugView>(debugView);
    changed = true;
  }
  changed |= ImGui::DragFloat("Probe visualization radius",
                              &candidate.debugProbeRadius, .005f, .0001f,
                              1000000.f, "%.4f");
  if (changed)
    trySetDdgiSettings(candidate);

  if (ImGui::TreeNode("Probe volume and ray quality")) {
    changed = ImGui::SliderFloat("Volume blend width (cells)", &candidate.volumeBlendCells,
                                  .1f, 4.f, "%.2f");
    if (changed)
      trySetDdgiSettings(candidate);
    for (uint32_t index = 0; index <= ddgiSettings_.additionalVolumes.size(); ++index) {
      ImGui::PushID(static_cast<int>(index));
      if (ImGui::RadioButton(index == 0 ? "Scene volume" : "Detail volume",
                            ddgiSelectedVolume_ == index))
        selectDdgiVolume(index);
      ImGui::PopID();
    }
    ImGui::BeginDisabled(ddgiVolumeDraftDirty_ || ddgiSettings_.additionalVolumes.size() >= 3);
    if (ImGui::Button("Add detail volume"))
      addDdgiDetailVolume();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(ddgiSelectedVolume_ == 0);
    if (ImGui::Button("Remove selected detail volume"))
      removeDdgiDetailVolume(ddgiSelectedVolume_);
    ImGui::EndDisabled();
    ImGui::InputScalar("Maximum fitted probes", ImGuiDataType_U32,
                       &ddgiFitProbeBudget_);
    if (ImGui::Button("Fit probe volume to scene"))
      requestDdgiSceneFit(ddgiFitProbeBudget_);
    ImGui::InputScalar("Maximum detail probes", ImGuiDataType_U32,
                       &ddgiDetailProbeBudget_);
    ImGui::BeginDisabled(ddgiVolumeDraftDirty_ || ddgiSettings_.additionalVolumes.size() >= 3);
    if (ImGui::Button("Fit detail volume to selected room or element"))
      requestDdgiDetailFit(ddgiDetailProbeBudget_);
    ImGui::EndDisabled();
    ImGui::TextWrapped("Select scene geometry or a BIM room/element, then fit a padded detail grid. "
                       "Existing grids and the shared memory budget are retained.");
    drawDdgiRoomPlanControls();
    ImGui::TextWrapped(
        "Fits the loaded model with equal cell spacing and a "
        "margin around its bounds. Larger probe budgets allow "
        "finer spacing. Fits the scene volume; detail volumes remain. Enable GI separately; refit after moving "
        "or loading a model.");
    if (!ddgiFitStatus_.empty())
      ImGui::TextWrapped("%s", ddgiFitStatus_.c_str());
    ImGui::Separator();
    ddgiVolumeDraftDirty_ |=
        ImGui::InputFloat3("First probe center", &ddgiVolumeDraft_.origin.x);
    ddgiVolumeDraftDirty_ |=
        ImGui::InputFloat3("Probe spacing", &ddgiVolumeDraft_.spacing.x);
    ddgiVolumeDraftDirty_ |=
        ImGui::InputScalarN("Probe counts (X/Y/Z)", ImGuiDataType_U32,
                            &ddgiVolumeDraft_.counts.x, 3);
    ddgiVolumeDraftDirty_ |= ImGui::InputScalar(
        "Rays per probe", ImGuiDataType_U32, &ddgiRaysPerProbeDraft_);
    ImGui::TextWrapped(
        "The origin is the first probe center. Coverage ends at "
        "origin + spacing * (counts - 1). Apply rebuilds the "
        "volume when needed and refreshes its lighting history.");
    ImGui::BeginDisabled(!ddgiVolumeDraftDirty_);
    if (ImGui::Button("Apply probe volume")) {
      auto draft = ddgiSettings_;
      if (ddgiSelectedVolume_ == 0)
        draft.volume = ddgiVolumeDraft_;
      else
        draft.additionalVolumes[ddgiSelectedVolume_ - 1] = ddgiVolumeDraft_;
      draft.resources.updates.raysPerProbe = ddgiRaysPerProbeDraft_;
      if (trySetDdgiSettings(draft))
        ddgiVolumeDraftDirty_ = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel probe volume edit")) {
      selectDdgiVolume(ddgiSelectedVolume_);
      ddgiControlError_.clear();
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  ImGui::EndDisabled();

  ImGui::BeginDisabled(ddgiVolumeDraftDirty_);
  if (ImGui::Button("Save scene GI preset"))
    requestDdgiPreset(DdgiPresetAction::Save);
  ImGui::SameLine();
  if (ImGui::Button("Load scene GI preset"))
    requestDdgiPreset(DdgiPresetAction::Load);
  ImGui::EndDisabled();
  if (!ddgiPresetStatus_.empty())
    ImGui::TextWrapped("%s", ddgiPresetStatus_.c_str());
  if (!ddgiPresetPath_.empty())
    ImGui::TextDisabled("%s", ddgiPresetPath_.c_str());

  if (!ddgiControlError_.empty())
    ImGui::TextWrapped("Settings were not applied: %s",
                       ddgiControlError_.c_str());
  uint64_t probeCount = uint64_t(ddgiSettings_.volume.counts.x) *
                              ddgiSettings_.volume.counts.y *
                              ddgiSettings_.volume.counts.z;
  for (const auto &volume : ddgiSettings_.additionalVolumes)
    probeCount += uint64_t(volume.counts.x) * volume.counts.y * volume.counts.z;
  ImGui::Text("%llu probes; %u awaiting refresh; content epoch %u",
              static_cast<unsigned long long>(probeCount),
              ddgiRuntime_.refreshRemainingProbes, ddgiRuntime_.contentEpoch);
  ImGui::Text("Updated %u probes / %u rays; update frame %llu",
              ddgiRuntime_.updatedProbes, ddgiRuntime_.tracedRays,
              static_cast<unsigned long long>(ddgiRuntime_.updateFrame));
  ImGui::Text("Next scheduled probe: %u", ddgiRuntime_.schedulingCursor);
  ImGui::Text("Probe allocations %.2f MiB; trace %.3f ms; update %.3f ms",
              double(ddgiRuntime_.allocatedBytes) / (1024. * 1024.),
              ddgiRuntime_.traceGpuMs, ddgiRuntime_.updateGpuMs);
  ImGui::TextDisabled("GPU timings describe the latest completed frame.");
  ImGui::TreePop();
}

void GuiManager::drawAssetStreamingOverlay(
    std::span<const container::renderer::AssetStreamingMarker> markers) {
  if (!initialized_ || !imguiFrameOpen_)
    return;
  using container::renderer::AssetStreamingOverlay;
  const bool textures = assetStreamingOverlay_ == AssetStreamingOverlay::TextureResidency;
  const auto* viewport = ImGui::GetMainViewport();
  auto* overlay = ImGui::GetBackgroundDrawList();
  constexpr ImU32 background = IM_COL32(14, 20, 28, 232);
  constexpr ImU32 colorFine = IM_COL32(152, 231, 206, 255);
  constexpr ImU32 colorCoarse = IM_COL32(162, 200, 255, 255);
  constexpr ImU32 colorLowest = IM_COL32(210, 183, 255, 255);
  constexpr ImU32 colorWaiting = IM_COL32(255, 208, 129, 255);
  std::vector<ImVec4> markerRects;
  markerRects.reserve(markers.size());
  for (const auto& marker : markers) {
    const auto label = (textures ? "Mip " : "LOD ") + std::to_string(marker.level);
    const auto size = ImGui::CalcTextSize(label.c_str());
    const ImVec2 point(viewport->Pos.x + marker.uv.x * viewport->Size.x,
                       viewport->Pos.y + marker.uv.y * viewport->Size.y);
    const ImVec2 topLeft(point.x - size.x * 0.5f - 5.0f, point.y - size.y * 0.5f - 3.0f);
    const ImVec2 bottomRight(topLeft.x + size.x + 10.0f, topLeft.y + size.y + 6.0f);
    // Centres in adjacent grid cells can still be closer than the label width.
    constexpr float spacing = 3.0f;
    const auto overlaps = [&](const ImVec4& rect) {
      return topLeft.x < rect.z + spacing && bottomRight.x + spacing > rect.x &&
             topLeft.y < rect.w + spacing && bottomRight.y + spacing > rect.y;
    };
    if (std::ranges::any_of(markerRects, overlaps))
      continue;
    markerRects.emplace_back(topLeft.x, topLeft.y, bottomRight.x, bottomRight.y);
    const auto color = marker.waitingForDetail ? colorWaiting
        : marker.level == 0 ? colorFine : marker.level == 1 ? colorCoarse : colorLowest;
    overlay->AddRectFilled(topLeft, bottomRight, background, 4.0f);
    overlay->AddRect(topLeft, bottomRight, color, 4.0f);
    overlay->AddText(ImVec2(topLeft.x + 5.0f, topLeft.y + 3.0f), color, label.c_str());
  }
  const char* legend = textures ? "Texture residency   |   Amber: finer mip requested"
                                : "Geometry LOD   |   0 full detail   1 reduced   2 coarse";
  if (markerRects.empty())
    legend = textures ? "Texture residency   |   No streamed textures in view"
                      : "Geometry LOD   |   No mesh bounds in view";
  const auto size = ImGui::CalcTextSize(legend);
  const ImVec2 topLeft(viewport->Pos.x + (viewport->Size.x - size.x) * 0.5f - 10.0f,
                       viewport->Pos.y + viewport->Size.y - size.y - 22.0f);
  overlay->AddRectFilled(topLeft, ImVec2(topLeft.x + size.x + 20.0f, topLeft.y + size.y + 12.0f),
                         background, 5.0f);
  overlay->AddText(ImVec2(topLeft.x + 10.0f, topLeft.y + 6.0f),
                   IM_COL32(226, 234, 243, 255), legend);
}

void GuiManager::openRendererDiagnostics(std::optional<RendererDiagnosticsTab> tab) {
  rendererTelemetryVisible_ = true;
  rendererDiagnosticsFocusRequested_ = true;
  if (tab)
    requestedRendererDiagnosticsTab_ = *tab;
}

namespace {
constexpr const char *kDiagnosticUnavailable = "Unavailable";
constexpr std::array kDiagnosticsPassFilters{GuiRenderPassState::Pending, GuiRenderPassState::Active,
    GuiRenderPassState::Disabled, GuiRenderPassState::Blocked, GuiRenderPassState::NotNeeded,
    GuiRenderPassState::Pending};
constexpr int kDiagnosticsBlockedPassFilter = 3;
static_assert(kDiagnosticsPassFilters[kDiagnosticsBlockedPassFilter] == GuiRenderPassState::Blocked);

constexpr std::array kDiagnosticsCpuPhases{
    std::pair{GuiRendererTelemetryPhase::WaitForFrame, "Frame wait"},
    std::pair{GuiRendererTelemetryPhase::Readbacks, "Readbacks"},
    std::pair{GuiRendererTelemetryPhase::AcquireImage, "Acquire image"},
    std::pair{GuiRendererTelemetryPhase::ImageFenceWait, "Image fence"},
    std::pair{GuiRendererTelemetryPhase::ResourceGrowth, "Resource growth"},
    std::pair{GuiRendererTelemetryPhase::Gui, "GUI"},
    std::pair{GuiRendererTelemetryPhase::SceneUpdate, "Scene update"},
    std::pair{GuiRendererTelemetryPhase::DescriptorUpdate, "Descriptors"},
    std::pair{GuiRendererTelemetryPhase::CommandRecord, "Command record"},
    std::pair{GuiRendererTelemetryPhase::QueueSubmit, "Queue submit"},
    std::pair{GuiRendererTelemetryPhase::Screenshot, "Screenshot"},
    std::pair{GuiRendererTelemetryPhase::Present, "Present"},
};

bool DiagnosticsHasGpuTiming(const GuiRendererTelemetrySnapshot &snapshot) {
  return snapshot.valid && (snapshot.graph.gpuTimedPasses > 0 || snapshot.timing.gpuKnownMs > 0.0f);
}

void PlotDiagnosticsHistory(const char *id, const char *label,
                            const std::vector<GuiRendererTelemetryHistorySample> &samples,
                            float GuiRendererTelemetryHistorySample::*measure, float maximum, float height) {
  struct HistoryView {
    const std::vector<GuiRendererTelemetryHistorySample> &samples;
    float GuiRendererTelemetryHistorySample::*measure;
  } view{samples, measure};
  const auto sample = [](void *data, int index) -> float {
    const auto &view = *static_cast<const HistoryView *>(data);
    return view.samples[static_cast<size_t>(index)].*view.measure;
  };
  ImGui::TextWrapped("%s", label);
  ImGui::PlotLines(id, sample, &view, static_cast<int>(samples.size()), 0, nullptr, 0.0f, maximum,
                   {ImGui::GetContentRegionAvail().x, height});
}

std::string DiagnosticTiming(float value, bool recorded) {
  if (!recorded || !std::isfinite(value) || value < 0.0f)
    return kDiagnosticUnavailable;
  char text[64];
  std::snprintf(text, sizeof(text), "%.3f ms", value);
  return text;
}

std::string DiagnosticExtent(uint32_t width, uint32_t height, const char *units) {
  if (width == 0 || height == 0)
    return kDiagnosticUnavailable;
  return std::to_string(width) + " x " + std::to_string(height) + " " + units;
}

struct DiagnosticWindowContext {
  std::string mode{kDiagnosticUnavailable};
  std::string visibility{kDiagnosticUnavailable};
  std::string monitor{kDiagnosticUnavailable};
  std::string monitorMode{kDiagnosticUnavailable};
  std::string monitorWorkArea{kDiagnosticUnavailable};
  std::string client{kDiagnosticUnavailable};
  std::string framebuffer{kDiagnosticUnavailable};
  std::string contentScale{kDiagnosticUnavailable};
  std::string nativeDpi{kDiagnosticUnavailable};
  std::string uiScale{kDiagnosticUnavailable};
  std::string backBuffer{kDiagnosticUnavailable};
  const void *monitorIdentity{};
  std::optional<uint32_t> refreshRate;
  std::optional<bool> framebufferMatchesBackBuffer;
};

GLFWmonitor *DiagnosticWindowedMonitor(GLFWwindow *window, int width, int height) {
  if (width <= 0 || height <= 0 || glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) return nullptr;

  // GLFW window position and monitor modes use screen coordinates. Select the
  // monitor containing the largest part of the client for a spanning window.
  int windowX = 0, windowY = 0;
  glfwGetWindowPos(window, &windowX, &windowY);
  int count = 0;
  GLFWmonitor **monitors = glfwGetMonitors(&count);
  GLFWmonitor *selected = nullptr;
  int64_t largestOverlap = 0;
  const auto intervalOverlap = [](int startA, int lengthA, int startB, int lengthB) {
    const auto end = std::min(int64_t{startA} + lengthA, int64_t{startB} + lengthB);
    return std::max(int64_t{0}, end - std::max(startA, startB));
  };
  for (int index = 0; monitors && index < count; ++index) {
    auto *monitor = monitors[index];
    const auto *mode = glfwGetVideoMode(monitor);
    if (!mode || mode->width <= 0 || mode->height <= 0) continue;
    int monitorX = 0, monitorY = 0;
    glfwGetMonitorPos(monitor, &monitorX, &monitorY);
    const int64_t overlap = intervalOverlap(windowX, width, monitorX, mode->width) *
                            intervalOverlap(windowY, height, monitorY, mode->height);
    if (overlap > largestOverlap) {
      selected = monitor;
      largestOverlap = overlap;
    }
  }
  return selected;
}

void ReadGlfwDiagnosticMonitor(GLFWmonitor *monitor, DiagnosticWindowContext &context) {
  if (!monitor)
    return;
  context.monitorIdentity = monitor;
  if (const auto *name = glfwGetMonitorName(monitor); name && *name)
    context.monitor = name;
  if (const auto *mode = glfwGetVideoMode(monitor); mode && mode->width > 0 && mode->height > 0) {
    context.monitorMode = DiagnosticExtent(mode->width, mode->height, "screen units");
    if (mode->refreshRate > 0)
      context.refreshRate = static_cast<uint32_t>(mode->refreshRate);
  }
  int workWidth = 0, workHeight = 0;
  glfwGetMonitorWorkarea(monitor, nullptr, nullptr, &workWidth, &workHeight);
  if (workWidth > 0 && workHeight > 0)
    context.monitorWorkArea = DiagnosticExtent(workWidth, workHeight, "screen units");
}

#ifdef _WIN32
bool ReadWindowsDiagnosticMonitor(GLFWwindow *window, DiagnosticWindowContext &context) {
  const HWND hwnd = glfwGetWin32Window(window);
  if (!hwnd)
    return false;

  // GetDpiForWindow was added in Windows 10 version 1607. Resolve it at
  // runtime so that older systems can still report GLFW content scale.
  using QueryDpi = UINT(WINAPI *)(HWND);
  static const auto queryDpi = reinterpret_cast<QueryDpi>(
      GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
  if (const UINT dpi = queryDpi ? queryDpi(hwnd) : 0; dpi)
    context.nativeDpi = std::to_string(dpi);

  // Win32 uses the restore rectangle for an iconic window and the nearest
  // display when the entire window is offscreen.
  const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFOEXA info{};
  info.cbSize = sizeof(info);
  if (!monitor || !GetMonitorInfoA(monitor, &info))
    return false;

  context.monitor = info.szDevice;
  int count = 0;
  GLFWmonitor **monitors = glfwGetMonitors(&count);
  for (int index = 0; monitors && index < count; ++index) {
    const auto *adapter = glfwGetWin32Adapter(monitors[index]);
    if (adapter && std::string_view(adapter) == info.szDevice) {
      if (const auto *name = glfwGetMonitorName(monitors[index]); name && *name)
        context.monitor = name;
      break;
    }
  }
  context.monitorIdentity = monitor;

  const auto extent = [](const RECT &rect) {
    const int64_t width = static_cast<int64_t>(rect.right) - rect.left;
    const int64_t height = static_cast<int64_t>(rect.bottom) - rect.top;
    return DiagnosticExtent(static_cast<uint32_t>(std::max<int64_t>(0, width)),
                            static_cast<uint32_t>(std::max<int64_t>(0, height)), "screen units");
  };
  context.monitorMode = extent(info.rcMonitor);
  context.monitorWorkArea = extent(info.rcWork);
  DEVMODEA mode{};
  mode.dmSize = sizeof(mode);
  if (EnumDisplaySettingsA(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
      (mode.dmFields & DM_DISPLAYFREQUENCY) && mode.dmDisplayFrequency > 1) {
    context.refreshRate = mode.dmDisplayFrequency;
  }
  return true;
}
#endif

DiagnosticWindowContext ReadDiagnosticWindowContext(const GuiRendererTelemetrySnapshot &snapshot) {
  DiagnosticWindowContext context;
  if (snapshot.valid) {
    context.backBuffer = DiagnosticExtent(snapshot.resources.swapchainWidth,
                                          snapshot.resources.swapchainHeight, "px");
  }
  const auto *viewport = ImGui::GetMainViewport();
  auto *window = viewport ? static_cast<GLFWwindow *>(viewport->PlatformHandle) : nullptr;
  if (!window)
    return context;

  const bool minimized = glfwGetWindowAttrib(window, GLFW_ICONIFIED) != 0;
  const bool visible = glfwGetWindowAttrib(window, GLFW_VISIBLE) != 0;
  const bool decorated = glfwGetWindowAttrib(window, GLFW_DECORATED) != 0;
  auto *monitor = glfwGetWindowMonitor(window);
  context.visibility = minimized ? "Minimized" : (visible ? "Visible" : "Hidden");
  if (monitor)
    context.mode = "Fullscreen";
  else if (glfwGetWindowAttrib(window, GLFW_MAXIMIZED))
    context.mode = decorated ? "Maximized" : "Maximized (borderless)";
  else
    context.mode = decorated ? "Windowed" : "Borderless";

  int width = 0, height = 0;
  glfwGetWindowSize(window, &width, &height);
  if (width > 0 && height > 0)
    context.client = DiagnosticExtent(width, height, "screen units");
#ifdef _WIN32
  if (!ReadWindowsDiagnosticMonitor(window, context))
#endif
  {
    if (!monitor && !minimized) monitor = DiagnosticWindowedMonitor(window, width, height);
    ReadGlfwDiagnosticMonitor(monitor, context);
  }
  if (context.refreshRate && context.monitorMode != kDiagnosticUnavailable)
    context.monitorMode += " at " + std::to_string(*context.refreshRate) + " Hz";
  glfwGetFramebufferSize(window, &width, &height);
  if (width > 0 && height > 0) {
    context.framebuffer = DiagnosticExtent(width, height, "px");
    const auto &resources = snapshot.resources;
    if (snapshot.valid && resources.swapchainWidth > 0 && resources.swapchainHeight > 0) {
      context.framebufferMatchesBackBuffer = static_cast<uint32_t>(width) == resources.swapchainWidth &&
                                             static_cast<uint32_t>(height) == resources.swapchainHeight;
    }
  }
  float scaleX = 0.0f, scaleY = 0.0f;
  glfwGetWindowContentScale(window, &scaleX, &scaleY);
  if (std::isfinite(scaleX) && std::isfinite(scaleY) && scaleX > 0.0f && scaleY > 0.0f) {
    char scale[64];
    if (scaleX == scaleY) {
      std::snprintf(scale, sizeof(scale), "%.0f%%", 100.0 * scaleX);
    } else {
      std::snprintf(scale, sizeof(scale), "%.0f%% X / %.0f%% Y", 100.0 * scaleX, 100.0 * scaleY);
    }
    context.contentScale = scale;
  }
  char uiScale[32];
  std::snprintf(uiScale, sizeof(uiScale), "%.0f%%", 100.0 * ImGui::GetStyle().FontScaleDpi);
  context.uiScale = uiScale;
  return context;
}

auto DiagnosticLiveWindowRows(const DiagnosticWindowContext &window) {
  using Row = std::pair<const char *, const std::string &>;
  return std::array{Row{"Window mode", window.mode}, Row{"Window visibility", window.visibility},
      Row{"Monitor", window.monitor},
      Row{"Monitor mode", window.monitorMode}, Row{"Monitor work area", window.monitorWorkArea},
      Row{"Window client", window.client},
      Row{"Framebuffer", window.framebuffer}, Row{"Window content scale", window.contentScale},
#ifdef _WIN32
      Row{"Windows window DPI", window.nativeDpi},
#endif
      Row{"Editor UI scale", window.uiScale}};
}

const char *DiagnosticFramebufferComparison(const DiagnosticWindowContext &window) {
  if (!window.framebufferMatchesBackBuffer) return kDiagnosticUnavailable;
  return *window.framebufferMatchesBackBuffer ? "Matches the current framebuffer" :
      "Differs from the current framebuffer. The window and back buffer are sampled at different times.";
}

const char *DiagnosticPresentationStatus(const DiagnosticWindowContext &window,
                                         const GuiRendererTelemetrySnapshot &snapshot) {
  if (window.mode == kDiagnosticUnavailable) return "Window unavailable";
  if (window.visibility == "Minimized") return "Window minimized";
  if (window.framebuffer == kDiagnosticUnavailable) return "Framebuffer unavailable";
  if (!snapshot.valid) return "Waiting for a submitted frame";
  if (!window.framebufferMatchesBackBuffer) return "Back buffer unavailable";
  if (!*window.framebufferMatchesBackBuffer) return "Extent mismatch (resize may be pending)";
  return snapshot.resources.presentation ? "Framebuffer and back buffer match" : "Presentation data unavailable";
}

void AppendPresentationTransition(std::string &text, std::string_view label,
                                  std::string_view before, std::string_view after) {
  if (!text.empty()) text += ", ";
  text.append(label).append(" ").append(before).append(" -> ").append(after);
}

template <typename VulkanEnum>
std::string DiagnosticVulkanEnum(int32_t code) {
  return std::format("{} ({})", vk::to_string(static_cast<VulkanEnum>(code)), code);
}

auto DiagnosticPresentationRows(const GuiRendererTelemetrySnapshot &snapshot,
                                const DiagnosticWindowContext &window) {
  using Row = std::pair<const char *, std::string>;
  const auto &resources = snapshot.resources;
  const auto &presentation = resources.presentation;
  const bool hasImages = snapshot.valid && resources.swapchainImageCount > 0;
  return std::array{
      Row{"Frame snapshot", snapshot.valid ? std::to_string(snapshot.frameIndex) : "Pending"},
      Row{"Presentation status", DiagnosticPresentationStatus(window, snapshot)},
      Row{"Back buffer", window.backBuffer},
      Row{"Back buffer comparison", DiagnosticFramebufferComparison(window)},
      Row{"Present mode", presentation ? DiagnosticVulkanEnum<vk::PresentModeKHR>(presentation->presentMode)
                                        : kDiagnosticUnavailable},
      Row{"Surface format", presentation ? DiagnosticVulkanEnum<vk::Format>(presentation->format)
                                           : kDiagnosticUnavailable},
      Row{"Color space", presentation ? DiagnosticVulkanEnum<vk::ColorSpaceKHR>(presentation->colorSpace)
                                        : kDiagnosticUnavailable},
      Row{"Swapchain generation", presentation ? std::to_string(presentation->generation) : kDiagnosticUnavailable},
      Row{"Swapchain images", hasImages ? std::to_string(resources.swapchainImageCount) : kDiagnosticUnavailable},
      Row{"Swapchain image", hasImages ? std::format("{} of {} (zero-based index)", snapshot.imageIndex,
                                                     resources.swapchainImageCount) : kDiagnosticUnavailable}};
}

std::string BuildWindowDiagnosticReport(const GuiRendererTelemetrySnapshot &snapshot,
                                       const DiagnosticWindowContext &window,
                                       std::string_view sessionContext,
                                       std::string_view presentationHistory) {
  std::string report = "Current window\n";
  for (const auto &[label, value] : DiagnosticLiveWindowRows(window))
    report.append(label).append(": ").append(value).append("\n");
  report += "\nVulkan presentation (last published frame)\n";
  for (const auto &[label, value] : DiagnosticPresentationRows(snapshot, window))
    report.append(label).append(": ").append(value).append("\n");
  if (!sessionContext.empty()) report.append(sessionContext);
  report.append(presentationHistory);
  return report;
}

std::string DiagnosticOptionalTiming(std::optional<float> value) {
  return DiagnosticTiming(value.value_or(0.0f), value.has_value());
}

std::string BuildRendererDiagnosticReport(std::string_view rendererName, std::string_view viewName,
                                          const GuiRendererTelemetryView &telemetry,
                                          const DiagnosticWindowContext &window,
                                          std::string_view sessionContext,
                                          std::string_view presentationHistory) {
  const auto &snapshot = telemetry.latest;
  std::string report = "Renderer Diagnostics\n\nCurrent editor state\n";
  const auto line = [&](std::string_view label, std::string_view value) {
    report.append(label).append(": ").append(value).append("\n");
  };
  const auto timingSource = [](const std::string &source) -> std::string_view {
    return source.empty() || source == "none" ? std::string_view{kDiagnosticUnavailable}
                                                : std::string_view{source};
  };
  line("Renderer", rendererName);
  line("Viewport display", viewName);
  report += '\n';
  report += BuildWindowDiagnosticReport(snapshot, window, sessionContext, presentationHistory);
  if (!snapshot.valid)
    return report;
  report += "\nFrame timing and pass state\n";
  const auto &graph = snapshot.graph;
  const float cpuFrame = TelemetryPhaseMs(snapshot, GuiRendererTelemetryPhase::Frame);
  line("CPU frame", DiagnosticTiming(cpuFrame, cpuFrame > 0.0f));
  line("CPU p95", DiagnosticTiming(telemetry.summary.p95CpuFrameMs, telemetry.summary.frameCount > 0));
  line("GPU timing at collection", DiagnosticTiming(snapshot.timing.gpuKnownMs, DiagnosticsHasGpuTiming(snapshot)));
  line("GPU timing source", timingSource(snapshot.timing.gpuSource));
  line("Pending graphics submissions at submit", snapshot.graphicsFramesInFlight
       ? std::to_string(*snapshot.graphicsFramesInFlight) : kDiagnosticUnavailable);
  line("GPU profiler", snapshot.gpuProfiler.available ? "Available" : kDiagnosticUnavailable);
  line("Profiler source", timingSource(snapshot.gpuProfiler.source));
  if (snapshot.gpuProfiler.available)
    line("GPU result latency", std::to_string(snapshot.gpuProfiler.resultLatencyFrames) + " frames");
  if (!snapshot.gpuProfiler.status.empty())
    line("GPU profiler status", snapshot.gpuProfiler.status);
  if (graph.totalPasses > 0) {
    line("Passes", std::to_string(graph.activePasses) + " active / " +
                   std::to_string(graph.skippedPasses) + " skipped / " + std::to_string(graph.totalPasses) + " total");
    line("Passes timed", std::to_string(graph.cpuTimedPasses) + " CPU / " +
                         std::to_string(graph.gpuTimedPasses) + " GPU");
  } else {
    line("Passes", kDiagnosticUnavailable);
  }

  report += "\nLatest retired graphics frame\n";
  if (const auto &retired = telemetry.latestRetiredGraphics) {
    line("Submitted frame", std::to_string(retired->frameIndex));
    line("GPU graphics span", DiagnosticOptionalTiming(retired->gpuGraphicsMs));
    line("Measured GPU pass sum", DiagnosticOptionalTiming(retired->gpuPassSumMs));
    line("Result latency", std::to_string(retired->resultLatencyFrames) + " submitted frames");
  } else {
    line("Retired graphics timing", kDiagnosticUnavailable);
  }

  report += "\nCPU phases\n";
  for (const auto &[phase, label] : kDiagnosticsCpuPhases) {
    const float value = TelemetryPhaseMs(snapshot, phase);
    line(label, DiagnosticTiming(value, value > 0.0f));
  }
  if (!snapshot.passes.empty()) {
    report += "\nRender passes (last published frame)\n";
    for (const auto &pass : snapshot.passes) {
      const auto status = pass.status.empty() ? kDiagnosticUnavailable : pass.status.c_str();
      std::string details = std::string(status) + " | CPU " + DiagnosticTiming(pass.cpuRecordMs, pass.cpuTimed) +
                            " | GPU " + DiagnosticTiming(pass.gpuKnownMs, pass.gpuTimed);
      if (!pass.blocker.empty())
        details += " | " + pass.blocker;
      line(pass.name, details);
    }
  }
  return report;
}
} // namespace

void GuiManager::recordRendererPresentationChanges() {
  constexpr size_t historyLimit = 12;
  constexpr double windowSampleInterval = 0.2;
  constexpr double resizeMergeInterval = 0.25;
  const double now = glfwGetTime();
  const auto &snapshot = rendererTelemetry_.latest;
  const auto push = [&](RendererPresentationChange change) {
    if (rendererPresentationChanges_.size() == historyLimit)
      rendererPresentationChanges_.pop_back();
    rendererPresentationChanges_.insert(rendererPresentationChanges_.begin(), std::move(change));
  };

  if (now >= rendererWindowNextSample_) {
    rendererWindowNextSample_ = now + windowSampleInterval;
    const auto window = ReadDiagnosticWindowContext(snapshot);
    if (window.mode != kDiagnosticUnavailable) {
      RendererWindowObservation observed{window.mode, window.visibility, window.monitor, window.contentScale,
                                         window.uiScale, window.monitorIdentity};
      if (const auto &last = rendererWindowObservation_) {
        std::string details;
        const auto observe = [&](std::string_view label, const std::string &prior, std::string &current) {
          if (current == kDiagnosticUnavailable) current = prior;
          if (prior != kDiagnosticUnavailable && prior != current)
            AppendPresentationTransition(details, label, prior, current);
        };
        observe("Window mode", last->mode, observed.mode);
        observe("Window visibility", last->visibility, observed.visibility);
        if (!observed.monitorIdentity) {
          observed.monitorIdentity = last->monitorIdentity;
          observed.monitor = last->monitor;
        } else if (last->monitorIdentity && observed.monitorIdentity != last->monitorIdentity) {
          if (observed.monitor == last->monitor) {
            if (!details.empty()) details += ", ";
            details += std::format("Monitor changed ({})", observed.monitor);
          } else {
            AppendPresentationTransition(details, "Monitor", last->monitor, observed.monitor);
          }
        }
        observe("Content scale", last->contentScale, observed.contentScale);
        observe("UI scale", last->uiScale, observed.uiScale);
        if (!details.empty()) {
          push({snapshot.valid ? std::format("After submitted frame {}", snapshot.frameIndex) : "Frame unavailable",
                "Window and display changed", std::move(details)});
          rendererSwapchainResizeStart_.reset();
        }
      }
      rendererWindowObservation_ = std::move(observed);
    }
  }

  const auto &resources = snapshot.resources;
  const auto &presentation = resources.presentation;
  if (!snapshot.valid || !presentation || !resources.swapchainWidth || !resources.swapchainHeight) return;
  const RendererSwapchainObservation observed{presentation->generation, resources.swapchainWidth,
      resources.swapchainHeight, presentation->presentMode, presentation->format, presentation->colorSpace};
  const auto last = std::exchange(rendererSwapchainObservation_, observed);
  if (!last || *last == observed) return;

  const bool configurationChanged = last->presentMode != observed.presentMode ||
      last->format != observed.format || last->colorSpace != observed.colorSpace;
  const bool recreated = last->generation != observed.generation;
  const bool mergeableRecreate = observed.generation > last->generation && !configurationChanged;
  const bool merge = mergeableRecreate && rendererSwapchainResizeStart_ &&
                     now - rendererSwapchainLastResize_ <= resizeMergeInterval;
  const auto &start = merge ? *rendererSwapchainResizeStart_ : *last;
  std::string details;
  if (start.generation != observed.generation) {
    AppendPresentationTransition(details, "Generation", std::to_string(start.generation),
                                 std::to_string(observed.generation));
  }
  if (start.width != observed.width || start.height != observed.height) {
    AppendPresentationTransition(details, "Back buffer", DiagnosticExtent(start.width, start.height, "px"),
                                 DiagnosticExtent(observed.width, observed.height, "px"));
  }
  if (start.presentMode != observed.presentMode) {
    AppendPresentationTransition(details, "Present mode", DiagnosticVulkanEnum<vk::PresentModeKHR>(start.presentMode),
                                 DiagnosticVulkanEnum<vk::PresentModeKHR>(observed.presentMode));
  }
  if (start.format != observed.format) {
    AppendPresentationTransition(details, "Surface format", DiagnosticVulkanEnum<vk::Format>(start.format),
                                 DiagnosticVulkanEnum<vk::Format>(observed.format));
  }
  if (start.colorSpace != observed.colorSpace) {
    AppendPresentationTransition(details, "Color space", DiagnosticVulkanEnum<vk::ColorSpaceKHR>(start.colorSpace),
                                 DiagnosticVulkanEnum<vk::ColorSpaceKHR>(observed.colorSpace));
  }
  RendererPresentationChange event{std::format("Submitted frame {}", snapshot.frameIndex),
      recreated ? "Swapchain recreated" : "Presentation changed", std::move(details)};
  if (merge) {
    rendererPresentationChanges_.front() = std::move(event);
  } else {
    push(std::move(event));
  }
  if (mergeableRecreate) {
    if (!merge) rendererSwapchainResizeStart_ = *last;
    rendererSwapchainLastResize_ = now;
  } else {
    rendererSwapchainResizeStart_.reset();
  }
}

std::string GuiManager::rendererPresentationChangesReport() const {
  std::string report = "\nRecent presentation changes\n";
  if (rendererPresentationChanges_.empty()) return report + "No changes recorded.\n";
  for (const auto &change : rendererPresentationChanges_)
    report += std::format("{} | {} | {}\n", change.frame, change.title, change.detail);
  return report;
}

std::pair<std::string_view, std::string_view> GuiManager::rendererDiagnosticsCurrentDisplay() const {
  const std::string_view rendererName = renderTechniqueDebugState_.displayName.empty()
      ? renderer::renderTechniqueDisplayName(activeRenderEngine_) : renderTechniqueDebugState_.displayName;
  const std::string_view viewName = renderer::isReferenceRayTechnique(activeRenderEngine_)
      ? (referencePathDisplay_ == renderer::ReferencePathDisplayMode::Beauty ? "Beauty" : "Standard error")
      : rasterDisplayLabel();
  return {rendererName, viewName};
}

void GuiManager::copyRendererDiagnosticsWindowDetails() {
  const auto &snapshot = rendererTelemetry_.latest;
  const auto report = "Renderer Diagnostics - Window details\n\n" +
      BuildWindowDiagnosticReport(snapshot, ReadDiagnosticWindowContext(snapshot),
                                  rendererDiagnosticsSessionReport(), rendererPresentationChangesReport());
  ImGui::SetClipboardText(report.c_str());
  setStatusMessage("Window details copied");
}

void GuiManager::drawRendererDiagnosticsActionsMenu(bool canDock) {
  constexpr const char *actionsMenu = "##RendererDiagnosticActions";
  if (ImGui::Button("Actions##DiagnosticActions"))
    ImGui::OpenPopup(actionsMenu);
  ShowItemTooltip("Window layout and diagnostics reports");
  if (ImGui::BeginPopup(actionsMenu)) {
    ImGui::SeparatorText("Panel layout");
    const auto place = [&](RendererDiagnosticsWindowAction action) {
      rendererDiagnosticsWindowAction_ = action;
      openRendererDiagnostics();
    };
    const bool restore = rendererDiagnosticsExpandedFrom_.has_value();
    if (ImGui::MenuItem(restore ? "Restore panel" : "Expand panel"))
      place(restore ? RendererDiagnosticsWindowAction::Restore : RendererDiagnosticsWindowAction::Expand);
    if (ImGui::MenuItem("Float panel"))
      place(RendererDiagnosticsWindowAction::Float);
    if (ImGui::MenuItem("Dock panel", nullptr, false, canDock))
      place(RendererDiagnosticsWindowAction::Dock);

    ImGui::SeparatorText("Report");
    if (ImGui::MenuItem("Copy window details"))
      copyRendererDiagnosticsWindowDetails();
    const bool copy = ImGui::MenuItem("Copy frame report");
    const bool save = ImGui::MenuItem("Save diagnostics report…");
    if (copy || save) {
      const auto [rendererName, viewName] = rendererDiagnosticsCurrentDisplay();
      auto report = BuildRendererDiagnosticReport(rendererName, viewName, rendererTelemetry_,
                                                   ReadDiagnosticWindowContext(rendererTelemetry_.latest),
                                                   rendererDiagnosticsSessionReport(), rendererPresentationChangesReport());
      if (copy) {
        ImGui::SetClipboardText(report.c_str());
        setStatusMessage("Frame report copied");
      } else {
        rendererDiagnosticsReportDraft_ = std::move(report);
        rendererDiagnosticsSaveRequested_ = true;
      }
    }
    ImGui::EndPopup();
  }
}

void GuiManager::drawRendererDiagnosticsSaveDialog() {
  constexpr const char *title = "Save diagnostics report";
  if (std::exchange(rendererDiagnosticsSaveRequested_, false)) {
    rendererDiagnosticsIncludeLogWarnings_ = false;
    rendererDiagnosticsReportError_.clear();
    ImGui::OpenPopup(title);
  }
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto workSize = ImGui::GetMainViewport()->WorkSize;
  const float width = std::min(430.0f * dpi, workSize.x * 0.90f);
  ImGui::SetNextWindowSizeConstraints({width, 0.0f}, {width, workSize.y * 0.90f});
  if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    return;

  ImGui::TextWrapped("Save the captured renderer settings, timings and pass states as a text file.");
  ImGui::Checkbox("Include logs", &rendererDiagnosticsIncludeLogWarnings_);
  ImGui::TextWrapped("Includes recent warnings and errors. Review included messages for local file paths before sharing.");
  bool close = false;
  if (ImGui::Button("Save as…")) {
    rendererDiagnosticsReportError_.clear();
    auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
    try {
      if (const auto path = PickNativeDiagnosticsReportPath(owner)) {
        auto report = rendererDiagnosticsReportDraft_;
        if (rendererDiagnosticsIncludeLogWarnings_) {
          report += "\nRecent warnings and errors\n";
          const auto messages = buildRendererDiagnosticsReportLogs();
          report += messages.empty() ? "No recent warnings or errors.\n" : messages;
        }
        auto status = "Saved diagnostics report to " + container::util::pathToUtf8(*path);
        container::util::writeFileAtomically(*path, report);
        setStatusMessage(std::move(status));
        close = true;
      }
    } catch (const std::exception &error) {
      rendererDiagnosticsReportError_ = error.what();
    }
  }
  const auto &style = ImGui::GetStyle();
  if (ImGui::GetContentRegionAvail().x >= ImGui::CalcTextSize("Save as…").x +
      ImGui::CalcTextSize("Cancel").x + 4.0f * style.FramePadding.x + style.ItemSpacing.x)
    ImGui::SameLine();
  const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
  if (close || cancel) {
    rendererDiagnosticsReportDraft_.clear();
    ImGui::CloseCurrentPopup();
  } else if (!rendererDiagnosticsReportError_.empty()) {
    ImGui::TextWrapped("%s", rendererDiagnosticsReportError_.c_str());
  }
  ImGui::EndPopup();
}

namespace {
bool IsDiagnosticsEditorDock(ImGuiID id) {
  const auto *node = ImGui::DockBuilderGetNode(id);
  if (!node || !node->IsLeafNode() || node->IsCentralNode())
    return false;
  while (node->ParentNode)
    node = node->ParentNode;
  return node->ID == ImHashStr(kEditorDockspace);
}

ImGuiID FindDiagnosticsEditorDock(ImGuiID previousDock) {
  if (IsDiagnosticsEditorDock(previousDock))
    return previousDock;
  // Prefer the inspector's tools dock when the previous split was removed.
  for (const char *name : {"Scene Controls", "Folder Assets", "Measurements", "Robot Sensors"}) {
    const auto *window = ImGui::FindWindowByName(name);
    const auto *saved = ImGui::FindWindowSettingsByID(ImHashStr(name));
    const ImGuiID dock = window ? window->DockId : saved ? saved->DockId : 0;
    if (IsDiagnosticsEditorDock(dock))
      return dock;
  }
  return 0;
}
} // namespace

void GuiManager::drawRendererTelemetryWindow(const GuiPanelBounds &workArea) {
  assetStreamingDetailsOpen_ = false;
  if (!initialized_ || !rendererTelemetryVisible_)
    return;

  const float scale = ImGui::GetStyle().FontScaleDpi;
  const glm::vec2 size{std::min(480.0f * scale, workArea.size.x * 0.46f),
                       std::min(630.0f * scale, workArea.size.y * 0.84f)};
  const auto defaults = constrainGuiPanelToWorkArea(
      workArea.position, workArea.size,
      {workArea.position + glm::vec2(workArea.size.x - size.x - 12.0f * scale,
                                    90.0f * scale), size});
  const auto action = std::exchange(rendererDiagnosticsWindowAction_, std::nullopt);
  if (!action) {
    ImGui::SetNextWindowPos({defaults.position.x, defaults.position.y}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({defaults.size.x, defaults.size.y}, ImGuiCond_FirstUseEver);
  }

  const auto *viewport = ImGui::GetMainViewport();
  const auto *window = ImGui::FindWindowByName(kRendererDiagnosticsWindow);
  const auto *saved = ImGui::FindWindowSettingsByID(ImHashStr(kRendererDiagnosticsWindow));
  RendererDiagnosticsPlacement previous{.bounds = defaults};
  if (window) {
    previous = {window->DockId, {{window->Pos.x, window->Pos.y}, {window->SizeFull.x, window->SizeFull.y}}};
  } else if (saved) {
    previous.dockId = saved->DockId;
    if ((!saved->ViewportId || saved->ViewportId == viewport->ID) && saved->Size.x > 0 && saved->Size.y > 0) {
      previous.bounds = {{viewport->Pos.x + saved->Pos.x, viewport->Pos.y + saved->Pos.y},
                         {saved->Size.x, saved->Size.y}};
    }
  }
  if (IsDiagnosticsEditorDock(previous.dockId))
    rendererDiagnosticsLastDockId_ = previous.dockId;

  const auto fitFloating = [&](GuiPanelBounds bounds, bool force) {
    const glm::vec2 fittedSize = glm::min(bounds.size, glm::max(workArea.size, glm::vec2(1.0f)));
    const glm::vec2 fittedPosition = glm::clamp(
        bounds.position, workArea.position, workArea.position + glm::max(workArea.size - fittedSize, glm::vec2(0.0f)));
    if (force || fittedSize != bounds.size)
      ImGui::SetNextWindowSize({fittedSize.x, fittedSize.y}, ImGuiCond_Always);
    if (force || fittedPosition != bounds.position)
      ImGui::SetNextWindowPos({fittedPosition.x, fittedPosition.y}, ImGuiCond_Always);
  };
  if (action) {
    switch (*action) {
    case RendererDiagnosticsWindowAction::Dock:
      if (const auto dock = FindDiagnosticsEditorDock(rendererDiagnosticsLastDockId_)) {
        rendererDiagnosticsExpandedFrom_.reset();
        ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
      } else {
        setStatusMessage("No tools dock is available. Reset the workspace layout to restore it.");
      }
      break;
    case RendererDiagnosticsWindowAction::Float: {
      rendererDiagnosticsExpandedFrom_.reset();
      const float padding = std::min(16.0f * scale, 0.04f * std::min(workArea.size.x, workArea.size.y));
      const glm::vec2 floatingSize = glm::max(glm::vec2(1.0f), glm::min(
          glm::vec2(900.0f, 640.0f) * scale, workArea.size - glm::vec2(2.0f * padding)));
      ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
      fitFloating({workArea.position + (workArea.size - floatingSize) * 0.5f, floatingSize}, true);
      break;
    }
    case RendererDiagnosticsWindowAction::Expand:
      rendererDiagnosticsExpandedFrom_ = previous;
      break;
    case RendererDiagnosticsWindowAction::Restore:
      if (auto placement = std::exchange(rendererDiagnosticsExpandedFrom_, std::nullopt)) {
        const auto dock = placement->dockId ? FindDiagnosticsEditorDock(placement->dockId) : 0;
        ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
        if (!dock)
          fitFloating(placement->bounds, true);
      }
      break;
    }
  } else if (!rendererDiagnosticsExpandedFrom_ && !previous.dockId &&
             (!window || window->Viewport == viewport) && !ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
             workArea.size.x >= 1.0f && workArea.size.y >= 1.0f) {
    // Recover a floating panel after a native resize or display scale change.
    fitFloating(previous.bounds, false);
  }

  ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoScrollbar;
  if (rendererDiagnosticsExpandedFrom_) {
    ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
    fitFloating(workArea, true);
    windowFlags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                   ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings;
  }
  if (std::exchange(rendererDiagnosticsFocusRequested_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (ImGui::Begin(kRendererDiagnosticsWindow, &rendererTelemetryVisible_, windowFlags)) {
    struct Section {
      RendererDiagnosticsTab id;
      const char *label;
      void (GuiManager::*draw)();
    };
    static constexpr std::array sections{
        Section{RendererDiagnosticsTab::Overview, "Overview", &GuiManager::drawRendererDiagnosticsOverview},
        Section{RendererDiagnosticsTab::Viewport, "Viewport", &GuiManager::drawRendererDiagnosticsViewport},
        Section{RendererDiagnosticsTab::Window, "Window", &GuiManager::drawRendererDiagnosticsWindow},
        Section{RendererDiagnosticsTab::Timing, "Timing", &GuiManager::drawRendererDiagnosticsTiming},
        Section{RendererDiagnosticsTab::Passes, "Passes", &GuiManager::drawRendererDiagnosticsPasses},
        Section{RendererDiagnosticsTab::AssetStreaming, "Asset streaming", &GuiManager::drawRendererDiagnosticsAssets},
        Section{RendererDiagnosticsTab::Logs, "Logs", &GuiManager::drawRendererDiagnosticsLogs}};
    if (const auto requested = std::exchange(requestedRendererDiagnosticsTab_, std::nullopt))
      rendererDiagnosticsTab_ = *requested;

    const auto &style = ImGui::GetStyle();
    const auto buttonWidth = [&](const char *label) {
      return ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
    };
    const float available = ImGui::GetContentRegionAvail().x;
    const float toolbarRight = ImGui::GetCursorPosX() + available;
    const float actionsWidth = buttonWidth("Actions");
    float allButtonsWidth = actionsWidth;
    float longestLabel = 0.0f;
    for (const auto &section : sections) {
      allButtonsWidth += buttonWidth(section.label) + style.ItemSpacing.x;
      longestLabel = std::max(longestLabel, ImGui::CalcTextSize(section.label).x);
    }
    const float pickerArrowWidth = ImGui::GetFrameHeight();
    const float minimumPickerWidth = pickerArrowWidth + ImGui::CalcTextSize("Aa").x;
    const bool tightenPadding = available < allButtonsWidth &&
        available < actionsWidth + style.ItemSpacing.x + minimumPickerWidth + 2.0f * style.FramePadding.x;
    if (tightenPadding) {
      const float compactPadding = std::min(style.FramePadding.x, 0.22f * ImGui::GetFontSize());
      ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {compactPadding, style.FramePadding.y});
    }
    if (available >= allButtonsWidth) {
      ImGui::PushID("DiagnosticSection");
      for (const auto &section : sections) {
        const bool selected = rendererDiagnosticsTab_ == section.id;
        ImGui::PushStyleColor(ImGuiCol_Button, selected ? style.Colors[ImGuiCol_ButtonActive] : ImVec4{});
        if (ImGui::Button(section.label))
          rendererDiagnosticsTab_ = section.id;
        ImGui::PopStyleColor();
        if (selected) {
          const auto min = ImGui::GetItemRectMin();
          const auto max = ImGui::GetItemRectMax();
          const float y = max.y - 2.0f * scale;
          ImGui::GetWindowDrawList()->AddLine({min.x + style.FramePadding.x, y},
              {max.x - style.FramePadding.x, y}, ImGui::GetColorU32(ImGuiCol_TabSelectedOverline), scale);
        }
        ImGui::SameLine();
      }
      ImGui::PopID();
      ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), toolbarRight - actionsWidth));
    } else {
      const float comboWidth = available - buttonWidth("Actions") - style.ItemSpacing.x;
      // The current caption may clip at narrow widths. Keep the navigation and
      // actions on one row when the picker fits, or when stacking would hide Actions.
      const bool tooShortToStack = ImGui::GetContentRegionAvail().y < 2.0f * ImGui::GetFrameHeightWithSpacing();
      const bool singleRow = comboWidth >= minimumPickerWidth + 2.0f * style.FramePadding.x ||
                             (tooShortToStack && comboWidth >= pickerArrowWidth);
      ImGui::SetNextItemWidth(singleRow ? comboWidth : -FLT_MIN);
      const auto current = std::ranges::find(sections, rendererDiagnosticsTab_, &Section::id);
      const float chooserWidth = std::min(ImGui::GetMainViewport()->WorkSize.x,
          longestLabel + 2.0f * style.WindowPadding.x + style.ScrollbarSize);
      ImGui::SetNextWindowSizeConstraints({chooserWidth, 0.0f}, {FLT_MAX, FLT_MAX});
      if (ImGui::BeginCombo("##DiagnosticsSection", current->label)) {
        for (const auto &section : sections) {
          const bool selected = rendererDiagnosticsTab_ == section.id;
          if (ImGui::Selectable(section.label, selected))
            rendererDiagnosticsTab_ = section.id;
          if (selected)
            ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
      } else {
        ImGui::SetItemTooltip("Diagnostics section  %s", current->label);
      }
      if (singleRow)
        ImGui::SameLine();
    }
    drawRendererDiagnosticsActionsMenu(FindDiagnosticsEditorDock(rendererDiagnosticsLastDockId_) != 0);
    if (tightenPadding)
      ImGui::PopStyleVar();
    ImGui::Separator();

    const auto section = std::ranges::find(sections, rendererDiagnosticsTab_, &Section::id);
    if (section->id == RendererDiagnosticsTab::Timing) {
      const bool paused = rendererDiagnosticsPausedTiming_.has_value();
      ImGui::BeginDisabled(!paused && !rendererTelemetry_.latest.valid);
      if (ImGui::Button(paused ? "Resume live###TimingPlayback" : "Pause timing###TimingPlayback")) {
        if (paused)
          rendererDiagnosticsPausedTiming_.reset();
        else
          rendererDiagnosticsPausedTiming_ = rendererTelemetry_;
      }
      ImGui::EndDisabled();
      ShowItemTooltip("Hold the frame data and history in Timing while rendering continues.");
      if (const auto &held = rendererDiagnosticsPausedTiming_) {
        const auto label = std::format("Paused on frame {}", held->latest.frameIndex);
        if (ImGui::GetContentRegionAvail().x >= buttonWidth("Resume live") + style.ItemSpacing.x +
                                                     ImGui::CalcTextSize(label.c_str()).x)
          ImGui::SameLine();
        ImGui::TextDisabled("%s", label.c_str());
      }
    }
    if (ImGui::BeginChild(section->label, {}))
      (this->*section->draw)();
    ImGui::EndChild();
    drawRendererDiagnosticsSaveDialog();
  }
  ImGui::End();
}

void GuiManager::drawRendererDiagnosticsOverview() {
  const auto [rendererName, viewName] = rendererDiagnosticsCurrentDisplay();
  const bool ray = renderer::isReferenceRayTechnique(activeRenderEngine_);
  const bool debugDisplay = ray ? referencePathDisplay_ != renderer::ReferencePathDisplayMode::Beauty
                                : gBufferViewMode_ != GBufferViewMode::Lit;
  const auto &style = ImGui::GetStyle();
  const auto sameLineIfFits = [&](const char *label) {
    const float width = ImGui::CalcTextSize(label, nullptr, true).x + 2.0f * style.FramePadding.x;
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
      ImGui::SameLine();
  };
  const ImVec4 caution{1.0f, 0.73f, 0.35f, 1.0f};
  const auto &latest = rendererTelemetry_.latest;

  const auto drawViewport = [&] {
    ImGui::SeparatorText("Viewport");
    ImGui::TextWrapped("%.*s", static_cast<int>(rendererName.size()), rendererName.data());
    if (debugDisplay)
      ImGui::PushStyleColor(ImGuiCol_Text, caution);
    ImGui::TextWrapped("Viewport display  %.*s", static_cast<int>(viewName.size()), viewName.data());
    if (debugDisplay) {
      ImGui::PopStyleColor();
      const char *reset = ray ? "Return to Beauty###OverviewResetDisplay" : "Return to Lit###OverviewResetDisplay";
      if (ImGui::SmallButton(reset)) {
        if (ray)
          referencePathDisplay_ = renderer::ReferencePathDisplayMode::Beauty;
        else
          gBufferViewMode_ = GBufferViewMode::Lit;
      }
      sameLineIfFits("Inspect viewport");
    }
    if (ImGui::SmallButton("Inspect viewport"))
      requestedRendererDiagnosticsTab_ = RendererDiagnosticsTab::Viewport;
    sameLineIfFits("Window details");
    if (ImGui::SmallButton("Window details"))
      requestedRendererDiagnosticsTab_ = RendererDiagnosticsTab::Window;
  };

  const auto drawAttention = [&] {
    const auto &resources = latest.resources;
    const auto blocked = std::ranges::count_if(renderPassToggles_, [](const RenderPassToggle &pass) {
      return pass.enabled && pass.state == GuiRenderPassState::Blocked;
    });
    const auto [warnings, errors] = log::rendererDiagnosticsLogCounts();
    const bool workloadWarning = latest.valid &&
        (resources.oitPoolOverflowed || resources.oitStorageRangeLimited || resources.clusteredLightingFallback);
    ImGui::SeparatorText("Attention");
    if (warnings > 0 || errors > 0) {
      ImGui::PushStyleColor(ImGuiCol_Text, errors > 0 ? ImVec4(1.0f, 0.48f, 0.49f, 1.0f) : caution);
      ImGui::TextWrapped("Recent logs  %zu %s / %zu %s", warnings, warnings == 1 ? "warning" : "warnings",
                         errors, errors == 1 ? "error" : "errors");
      ImGui::PopStyleColor();
      sameLineIfFits("Warnings and errors");
      if (ImGui::SmallButton("Warnings and errors"))
        openRendererDiagnosticsWarnings();
    }
    if (freezeCulling_) {
      ImGui::PushStyleColor(ImGuiCol_Text, caution);
      ImGui::TextWrapped("Culling camera is frozen");
      ImGui::PopStyleColor();
      sameLineIfFits("Resume culling");
      if (ImGui::SmallButton("Resume culling"))
        freezeCulling_ = false;
    }
    if (blocked > 0) {
      ImGui::TextWrapped("%td requested %s blocked", blocked, blocked == 1 ? "pass is" : "passes are");
      sameLineIfFits("Blocked passes");
      if (ImGui::SmallButton("Blocked passes")) {
        rendererDiagnosticsPassFilter_ = kDiagnosticsBlockedPassFilter;
        rendererDiagnosticsPassSearch_.clear();
        requestedRendererDiagnosticsTab_ = RendererDiagnosticsTab::Passes;
      }
    }
    if (workloadWarning) {
      ImGui::PushStyleColor(ImGuiCol_Text, caution);
      if (resources.oitPoolOverflowed)
        ImGui::TextWrapped("Transparency node pool overflow");
      else if (resources.oitStorageRangeLimited)
        ImGui::TextWrapped("Transparency storage limited by GPU buffer range");
      if (resources.clusteredLightingFallback)
        ImGui::TextWrapped("Clustered lighting fallback active");
      ImGui::PopStyleColor();
      sameLineIfFits("Timing and workload");
      if (ImGui::SmallButton("Timing and workload"))
        requestedRendererDiagnosticsTab_ = RendererDiagnosticsTab::Timing;
    }
    if (latest.valid && blocked == 0 && !workloadWarning && warnings == 0 && errors == 0 && !freezeCulling_)
      ImGui::TextDisabled("No active alerts.");
  };

  const auto drawPerformance = [&] {
    ImGui::SeparatorText("Frame performance");
    if (!latest.valid) {
      ImGui::TextWrapped("Waiting for the first frame snapshot.");
      return;
    }
    if (ImGui::SmallButton("Inspect timing"))
      requestedRendererDiagnosticsTab_ = RendererDiagnosticsTab::Timing;

    const auto &summary = rendererTelemetry_.summary;
    const auto &retired = rendererTelemetry_.latestRetiredGraphics;
    const float cpuFrame = TelemetryPhaseMs(latest, GuiRendererTelemetryPhase::Frame);
    const float width = ImGui::GetContentRegionAvail().x;
    const float labelWidth = ImGui::CalcTextSize("Graphics span").x;
    const bool tiles = width >= 3.0f * (labelWidth + 2.0f * style.CellPadding.x);
    const bool inlineValue = !tiles && width >= labelWidth + ImGui::CalcTextSize(kDiagnosticUnavailable).x +
                                                 4.0f * style.CellPadding.x;
    const int columns = tiles ? 3 : inlineValue ? 2 : 1;
    if (ImGui::BeginTable("##OverviewTiming", columns, ImGuiTableFlags_BordersInnerV)) {
      if (inlineValue) {
        ImGui::TableSetupColumn("Metric", ImGuiTableColumnFlags_WidthFixed, labelWidth);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
      }
      const auto metric = [&](const char *label, float milliseconds, bool recorded) {
        ImGui::TableNextColumn();
        if (ImGui::TableGetColumnIndex() == 0)
          ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(ImGuiCol_FrameBg));
        ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("%s", label);
        ImGui::PopStyleColor();
        if (inlineValue)
          ImGui::TableNextColumn();
        if (tiles)
          ImGui::PushFont(nullptr, style.FontSizeBase * 1.18f);
        ImGui::TextWrapped("%s", DiagnosticTiming(milliseconds, recorded).c_str());
        if (tiles)
          ImGui::PopFont();
      };
      metric("CPU frame", cpuFrame, cpuFrame > 0.0f);
      metric("CPU p95", summary.p95CpuFrameMs, summary.frameCount > 0);
      metric("Graphics span", retired && retired->gpuGraphicsMs ? *retired->gpuGraphicsMs : 0.0f,
             retired && retired->gpuGraphicsMs.has_value());
      ImGui::EndTable();
    }
    ImGui::TextWrapped("Frame %llu  |  %u active passes / %u skipped",
        static_cast<unsigned long long>(latest.frameIndex), latest.graph.activePasses, latest.graph.skippedPasses);
    if (retired && retired->gpuGraphicsMs)
      ImGui::TextWrapped("Graphics span from completed frame %llu",
                         static_cast<unsigned long long>(retired->frameIndex));
    const auto &history = rendererTelemetry_.history;
    if (history.size() > 1) {
      ImGui::Spacing();
      ImGui::PushStyleColor(ImGuiCol_PlotLines, style.Colors[ImGuiCol_CheckMark]);
      PlotDiagnosticsHistory("##OverviewCpuHistory", "CPU frame history (ms)", history,
          &GuiRendererTelemetryHistorySample::cpuFrameMs, std::max(16.67f, summary.maxCpuFrameMs),
          3.5f * ImGui::GetTextLineHeightWithSpacing());
      ImGui::PopStyleColor();
    }
  };

  const float columnWidth = 290.0f * style.FontScaleDpi;
  const bool wide = ImGui::GetContentRegionAvail().x >= 2.0f * (columnWidth + 2.0f * style.CellPadding.x);
  if (wide && !ImGui::BeginTable("##OverviewColumns", 2,
                                 ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV))
    return;
  if (wide)
    ImGui::TableNextColumn();
  drawViewport();
  drawAttention();
  if (wide)
    ImGui::TableNextColumn();
  drawPerformance();
  if (wide)
    ImGui::EndTable();
}

namespace {
auto DiagnosticsSessionRows(const GuiRendererDiagnosticsSession &session) {
  using Row = std::pair<const char *, const std::string &>;
  return std::array{Row{"Adapter", session.adapter}, Row{"Device Vulkan API", session.vulkanApi},
      Row{"Driver", session.driverName}, Row{"Driver version (Vulkan code)", session.driverVersion},
      Row{"Build revision", session.buildRevision}, Row{"Validation", session.validation}};
}
} // namespace

std::string GuiManager::rendererDiagnosticsSessionReport() const {
  std::string report = "\nDevice and session\n";
  for (const auto &[label, value] : DiagnosticsSessionRows(rendererDiagnosticsSession_)) {
    const std::string_view text = value.empty() ? kDiagnosticUnavailable : std::string_view{value};
    report.append(label).append(": ").append(text).append("\n");
  }
  return report;
}

void GuiManager::drawRendererDiagnosticsViewport() {
  ImGui::TextUnformatted("Display mode");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (renderer::isReferenceRayTechnique(activeRenderEngine_)) {
    drawReferenceDisplaySelector("##DiagnosticReferenceDisplay");
    ImGui::BeginDisabled(referencePathDisplay_ == renderer::ReferencePathDisplayMode::Beauty);
    if (ImGui::Button("Return to Beauty"))
      referencePathDisplay_ = renderer::ReferencePathDisplayMode::Beauty;
    ImGui::EndDisabled();
    if (!referencePathStatus_.empty())
      ImGui::TextWrapped("%s", referencePathStatus_.c_str());
  } else {
    drawRasterDisplaySelector("##DiagnosticRasterDisplay");
    if (gBufferViewMode_ == GBufferViewMode::CaptureCoverage)
      ImGui::TextWrapped("Brightness shows visible capture opacity. Black includes gaps and occluded areas.");
    else if (gBufferViewMode_ == GBufferViewMode::CaptureOverlap)
      ImGui::TextWrapped("Cyan shows visible capture opacity and red shows visible transparent mesh opacity. "
                        "Mixed color marks pixels with both contributions.");
    else if (gBufferViewMode_ == GBufferViewMode::CaptureOcclusion)
      ImGui::TextWrapped("Cyan shows capture opacity in front of opaque scene geometry. Amber shows capture "
                        "opacity behind it. Use layer visibility to isolate the geometry you are checking.");
    ImGui::BeginDisabled(gBufferViewMode_ == GBufferViewMode::Lit);
    if (ImGui::Button("Return to Lit"))
      gBufferViewMode_ = GBufferViewMode::Lit;
    ImGui::EndDisabled();
  }

  if (ImGui::SmallButton("Window and device details"))
    requestedRendererDiagnosticsTab_ = RendererDiagnosticsTab::Window;
  if (ImGui::CollapsingHeader("GPU culling", ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::Checkbox("Freeze culling camera (F8)", &freezeCulling_);
    if (freezeCulling_)
      ImGui::TextColored(ImVec4(1.0f, 0.68f, 0.22f, 1.0f), "Culling is frozen");
    const uint32_t frustumCulled = cullStatsTotal_ - std::min(cullStatsTotal_, cullStatsFrustum_);
    const uint32_t occlusionCulled = cullStatsFrustum_ - std::min(cullStatsFrustum_, cullStatsOcclusion_);
    ImGui::Text("Input  %u", cullStatsTotal_);
    ImGui::TextWrapped("Frustum  %u passed / %u culled", cullStatsFrustum_, frustumCulled);
    ImGui::TextWrapped("Occlusion  %u passed / %u culled", cullStatsOcclusion_, occlusionCulled);
  }
  if (!renderTechniqueDebugState_.panels.empty() && ImGui::CollapsingHeader("Technique diagnostics")) {
    for (const auto &panel : renderTechniqueDebugState_.panels) {
      const char *title = panel.title.empty() ? panel.id.c_str() : panel.title.c_str();
      ImGui::PushID(panel.id.c_str());
      if (ImGui::TreeNode(title)) {
        for (const auto &control : panel.controls) {
          ImGui::TextWrapped("%s", control.label.c_str());
          ShowItemTooltip(control.kind);
        }
        ImGui::TreePop();
      }
      ImGui::PopID();
    }
  }
}

void GuiManager::drawRendererDiagnosticsWindow() {
  const auto window = ReadDiagnosticWindowContext(rendererTelemetry_.latest);
  const auto &snapshot = rendererTelemetry_.latest;
  const auto &style = ImGui::GetStyle();
  const char *status = DiagnosticPresentationStatus(window, snapshot);
  const bool statusInline = ImGui::CalcTextSize("Copy window details").x + ImGui::CalcTextSize(status).x +
                            2.0f * style.FramePadding.x + style.ItemSpacing.x <= ImGui::GetContentRegionAvail().x;
  const bool showCopy = ImGui::GetContentRegionAvail().y >= ImGui::GetFrameHeight();
  if (showCopy) {
    if (ImGui::Button("Copy window details"))
      copyRendererDiagnosticsWindowDetails();
    ShowItemTooltip("Copy window, device, and swapchain information to the clipboard.");
    if (statusInline) {
      ImGui::SameLine();
      ImGui::AlignTextToFramePadding();
    }
  }
  const bool mismatch = window.framebufferMatchesBackBuffer == false && window.visibility != "Minimized";
  if (mismatch)
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.68f, 0.22f, 1.0f));
  ImGui::TextWrapped("%s", status);
  if (mismatch)
    ImGui::PopStyleColor();

  ImGui::SeparatorText("Display and resolution");
  if (window.mode != kDiagnosticUnavailable)
    ImGui::TextWrapped("%s  |  %s", window.mode.c_str(), window.visibility.c_str());

  const float summaryWidth = ImGui::GetContentRegionAvail().x;
  const float metricWidth = std::max(ImGui::CalcTextSize("Vulkan back buffer").x,
                                     ImGui::CalcTextSize("Window / UI scale").x) + 2.0f * style.CellPadding.x;
  const int columns = summaryWidth >= 3.0f * metricWidth ? 3 : (summaryWidth >= 2.0f * metricWidth ? 2 : 1);
  if (ImGui::BeginTable("##DiagnosticsWindowSummary", columns, ImGuiTableFlags_SizingStretchSame |
                        ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInner)) {
    const auto metric = [&](const char *label, const std::string &value) {
      ImGui::TableNextColumn();
      ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
      ImGui::TextWrapped("%s", label);
      ImGui::PopStyleColor();
      ImGui::TextWrapped("%s", value.c_str());
    };
    metric("Window client", window.client);
    metric("Framebuffer", window.framebuffer);
    metric("Vulkan back buffer", window.backBuffer);
    const auto scale = window.contentScale == window.uiScale ? window.uiScale :
        std::format("{} window / {} UI", window.contentScale, window.uiScale);
    metric("Window / UI scale", scale);
    ShowItemTooltip("Native window content scale and the scale applied to the editor UI.");
    const auto display = window.refreshRate ? std::format("{}  |  {} Hz", window.monitor, *window.refreshRate)
                                           : window.monitor;
    metric("Display", display);
    const auto &presentation = snapshot.resources.presentation;
    const auto presentMode = snapshot.valid && presentation
        ? vk::to_string(static_cast<vk::PresentModeKHR>(presentation->presentMode)) : kDiagnosticUnavailable;
    metric("Present mode", presentMode);
    ShowItemTooltip("Presentation mode of the Vulkan swapchain from the last submitted frame.");
    ImGui::EndTable();
  }

  bool viewHistory = false;
  if (!rendererPresentationChanges_.empty()) {
    ImGui::SeparatorText("Latest change");
    const auto &change = rendererPresentationChanges_.front();
    const auto caption = std::format("{}  |  {}", change.title, change.frame);
    const float actionWidth = ImGui::CalcTextSize("View changes").x + 2.0f * style.FramePadding.x;
    const bool inlineAction = ImGui::GetContentRegionAvail().x >=
        ImGui::CalcTextSize(caption.c_str()).x + style.ItemSpacing.x + actionWidth;
    ImGui::TextWrapped("%s", caption.c_str());
    if (inlineAction)
      ImGui::SameLine();
    viewHistory = ImGui::SmallButton("View changes");
  }
  ImGui::Spacing();

  const float labelWidth = ImGui::CalcTextSize("Driver version (Vulkan code)").x;
  const float minimumTableWidth = labelWidth + ImGui::CalcTextSize("1920 x 1080 screen units").x +
                                  4.0f * style.CellPadding.x;
  const bool sideBySide = ImGui::GetContentRegionAvail().x >= minimumTableWidth;
  const auto beginDetails = [&](const char *id) {
    if (!ImGui::BeginTable(id, sideBySide ? 2 : 1, ImGuiTableFlags_RowBg))
      return false;
    if (sideBySide) {
      ImGui::TableSetupColumn("Property", ImGuiTableColumnFlags_WidthFixed, labelWidth);
      ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
    }
    return true;
  };
  const auto detail = [&](const char *label, const char *value) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("%s", label);
    ImGui::PopStyleColor();
    if (sideBySide)
      ImGui::TableNextColumn();
    ImGui::TextWrapped("%s", value);
  };

  if (ImGui::CollapsingHeader("Monitor details") && beginDetails("##DiagnosticsMonitorDetails")) {
    detail("Monitor", window.monitor.c_str());
    detail("Monitor mode", window.monitorMode.c_str());
    detail("Monitor work area", window.monitorWorkArea.c_str());
#ifdef _WIN32
    detail("Windows window DPI", window.nativeDpi.c_str());
#endif
    ImGui::EndTable();
  }

  if (ImGui::CollapsingHeader("Vulkan presentation") && beginDetails("##DiagnosticsPresentationDetails")) {
    for (const auto &[label, value] : DiagnosticPresentationRows(snapshot, window)) {
      if (std::string_view{label} != "Presentation status" && std::string_view{label} != "Back buffer")
        detail(label, value.c_str());
    }
    ImGui::EndTable();
  }

  if (ImGui::CollapsingHeader("Device and session") && beginDetails("##DiagnosticsDeviceDetails")) {
    for (const auto &[label, value] : DiagnosticsSessionRows(rendererDiagnosticsSession_))
      detail(label, value.empty() ? kDiagnosticUnavailable : value.c_str());
    ImGui::EndTable();
  }

  const auto historyHeading = std::format("Recent changes ({})###DiagnosticsWindowHistory",
                                          rendererPresentationChanges_.size());
  if (viewHistory)
    ImGui::SetNextItemOpen(true, ImGuiCond_Always);
  if (ImGui::CollapsingHeader(historyHeading.c_str())) {
    if (viewHistory)
      ImGui::SetScrollHereY(0.08f);
    if (!rendererPresentationChanges_.empty() && ImGui::SmallButton("Back to summary"))
      ImGui::SetScrollY(0.0f);
    if (rendererPresentationChanges_.empty()) {
      ImGui::TextDisabled("No changes recorded.");
    } else if (beginDetails("##DiagnosticsPresentationHistory")) {
      for (const auto &change : rendererPresentationChanges_) {
        const auto description = std::format("{} | {}", change.frame, change.detail);
        detail(change.title.c_str(), description.c_str());
      }
      ImGui::EndTable();
    }
  }
}

namespace {
const char *RenderPassStateLabel(GuiRenderPassState state) {
  switch (state) {
    case GuiRenderPassState::Pending: return "Pending";
    case GuiRenderPassState::Active: return "Active";
    case GuiRenderPassState::Disabled: return "Disabled";
    case GuiRenderPassState::Blocked: return "Blocked";
    case GuiRenderPassState::NotNeeded: return "Not needed";
  }
  return "Pending";
}

bool SameRenderPass(const RenderPassToggle &pass, std::optional<uint32_t> id,
                    std::string_view name) {
  return pass.passId && id ? pass.passId == id : pass.name == name;
}
} // namespace

void GuiManager::drawRendererDiagnosticsPasses() {
  if (renderPassToggles_.empty()) {
    ImGui::TextDisabled("No render passes available");
    return;
  }

  auto selected = std::ranges::find_if(renderPassToggles_, [&](const auto &pass) {
    return SameRenderPass(pass, rendererDiagnosticsSelectedPassId_, rendererDiagnosticsSelectedPassName_);
  });
  const auto matches = [&](const RenderPassToggle &pass) {
    return (rendererDiagnosticsPassFilter_ == 0 || pass.state == kDiagnosticsPassFilters[rendererDiagnosticsPassFilter_]) &&
           (rendererDiagnosticsPassFilter_ != kDiagnosticsBlockedPassFilter || pass.enabled) &&
           (ContainsCaseInsensitive(pass.name, rendererDiagnosticsPassSearch_) ||
            ContainsCaseInsensitive(pass.dependencyNote, rendererDiagnosticsPassSearch_));
  };

  const auto &style = ImGui::GetStyle();
  const float width = ImGui::GetContentRegionAvail().x;
  const float rowHeight = ImGui::GetFrameHeightWithSpacing();
  const float optionsWidth = ImGui::CalcTextSize("Options").x + 2.0f * style.FramePadding.x;
  const float statusWidth = ImGui::CalcTextSize("Not needed").x + 2.0f * style.FramePadding.x + ImGui::GetFrameHeight();
  const float searchMin = ImGui::CalcTextSize("Search passes").x + 2.0f * style.FramePadding.x;
  const bool inlineStatus = width >= searchMin + statusWidth + optionsWidth + 2.0f * style.ItemSpacing.x;
  const bool inlineOptions = width >= searchMin + optionsWidth + style.ItemSpacing.x;
  const auto drawStatus = [&](float itemWidth) {
    ImGui::SetNextItemWidth(itemWidth);
    ImGui::Combo("##PassStatus", &rendererDiagnosticsPassFilter_,
                 "All states\0Active\0Disabled\0Blocked\0Not needed\0Pending\0");
    ShowItemTooltip("Filter by effective pass state");
  };

  const float searchWidth = width - (inlineOptions ? optionsWidth + style.ItemSpacing.x : 0.0f) -
      (inlineStatus ? statusWidth + style.ItemSpacing.x : 0.0f);
  ImGui::SetNextItemWidth(std::max(1.0f, searchWidth));
  ImGui::InputTextWithHint("##PassSearch", "Search passes", &rendererDiagnosticsPassSearch_);
  if (inlineStatus) {
    ImGui::SameLine();
    drawStatus(statusWidth);
  }
  if (inlineOptions)
    ImGui::SameLine();
  if (ImGui::Button("Options##PassOptions"))
    ImGui::OpenPopup("##PassOptions");
  ShowItemTooltip("Filters and pass controls");

  const auto &latest = rendererTelemetry_.latest;
  const auto drawCount = [&] {
    ImGui::TextDisabled("%td of %zu passes", std::ranges::count_if(renderPassToggles_, matches),
                        renderPassToggles_.size());
  };
  const bool showCount = ImGui::GetContentRegionAvail().y >= 10.0f * rowHeight;
  bool openDetails = false;
  if (ImGui::BeginPopup("##PassOptions")) {
    if (!inlineStatus) {
      drawStatus(-FLT_MIN);
      ImGui::Separator();
    }
    if (!showCount)
      drawCount();
    if (ImGui::MenuItem("Reset filters", nullptr, false,
                        rendererDiagnosticsPassFilter_ != 0 || !rendererDiagnosticsPassSearch_.empty())) {
      rendererDiagnosticsPassFilter_ = 0;
      rendererDiagnosticsPassSearch_.clear();
    }
    openDetails = ImGui::MenuItem("Inspect selected pass", nullptr, false, selected != renderPassToggles_.end());
    ImGui::Separator();
    if (ImGui::MenuItem("Enable all passes")) {
      for (auto &pass : renderPassToggles_)
        pass.enabled = true;
    }
    if (ImGui::MenuItem("Disable optional")) {
      for (auto &pass : renderPassToggles_)
        pass.enabled = pass.locked;
    }
    ImGui::EndPopup();
  }
  if (showCount) {
    drawCount();
    if (latest.valid) {
      const auto text = std::format("Last frame  {} active / {} skipped",
                                    latest.graph.activePasses, latest.graph.skippedPasses);
      if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + ImGui::CalcTextSize(text.c_str()).x <= width)
        ImGui::SameLine();
      ImGui::TextWrapped("%s", text.c_str());
    }
  }

  const auto drawDetails = [&] {
    if (selected == renderPassToggles_.end()) {
      ImGui::TextWrapped("Select a pass for details.");
      return;
    }
    ImGui::SeparatorText("Selected pass");
    ImGui::TextWrapped("%s", selected->name.c_str());
    if (!matches(*selected))
      ImGui::TextDisabled("Outside the current filters");
    ImGui::TextWrapped("State  %s", RenderPassStateLabel(selected->state));
    ImGui::BeginDisabled(selected->locked);
    ImGui::Checkbox("Enabled (requested)", &selected->enabled);
    ImGui::EndDisabled();
    if (selected->locked && selected->dependencyNote.empty())
      ImGui::TextWrapped("Protected core pass");
    if (!selected->dependencyNote.empty())
      ImGui::TextWrapped("%s", selected->dependencyNote.c_str());

    const auto sample = std::ranges::find(latest.passes, selected->name, &GuiRendererPassTelemetry::name);
    if (!latest.valid || sample == latest.passes.end()) {
      ImGui::TextDisabled("Waiting for pass telemetry");
      return;
    }
    if (!sample->status.empty() && sample->status != RenderPassStateLabel(selected->state))
      ImGui::TextWrapped("Last frame  %s", sample->status.c_str());
    if (!sample->blocker.empty() && !ContainsCaseInsensitive(selected->dependencyNote, sample->blocker))
      ImGui::TextWrapped("Last frame blocker  %s", sample->blocker.c_str());
    if (sample->cpuTimed)
      ImGui::Text("CPU record  %.3f ms", sample->cpuRecordMs);
    else
      ImGui::TextDisabled("CPU record  Unavailable");
    if (sample->gpuTimed)
      ImGui::Text("Known GPU  %.3f ms", sample->gpuKnownMs);
    else
      ImGui::TextDisabled("Known GPU  Unavailable");
  };

  const auto available = ImGui::GetContentRegionAvail();
  const bool sideBySide = available.x >= 34.0f * ImGui::GetFontSize() && available.y >= 5.0f * rowHeight;
  const bool stacked = !sideBySide && available.y >= 9.0f * rowHeight;
  const bool inlineDetails = sideBySide || stacked;
  const float bodyHeight = std::max(rowHeight, available.y);
  const float listHeight = stacked ? bodyHeight * 0.5f : bodyHeight;
  const float listWidth = sideBySide ? (available.x - style.ItemSpacing.x) * 0.55f : 0.0f;
  const ImVec2 listSize(listWidth, listHeight);

  if (std::ranges::none_of(renderPassToggles_, matches)) {
    if (ImGui::BeginChild("##DiagnosticsPassEmptyList", listSize))
      ImGui::TextWrapped("No passes match the filters.");
    ImGui::EndChild();
  } else {
    constexpr auto flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##DiagnosticsPasses", 2, flags, listSize)) {
      ImGui::TableSetupColumn("Pass", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed,
                              ImGui::CalcTextSize("Not needed").x);
      if (listHeight >= 2.0f * rowHeight) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
      }
      for (auto passIt = renderPassToggles_.begin(); passIt != renderPassToggles_.end(); ++passIt) {
        const auto &pass = *passIt;
        if (!matches(pass))
          continue;
        if (pass.passId)
          ImGui::PushID(static_cast<int>(*pass.passId));
        else
          ImGui::PushID(pass.name.c_str());
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool isSelected = passIt == selected;
        if (ImGui::Selectable(pass.name.c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns)) {
          selected = passIt;
          rendererDiagnosticsSelectedPassId_ = pass.passId;
          rendererDiagnosticsSelectedPassName_ = pass.name;
          openDetails = !inlineDetails;
        }
        ShowItemTooltip(pass.name);
        ImGui::TableNextColumn();
        const auto *state = RenderPassStateLabel(pass.state);
        if (pass.state == GuiRenderPassState::Blocked)
          ImGui::TextColored(ImVec4(1.0f, 0.68f, 0.22f, 1.0f), "%s", state);
        else
          ImGui::TextUnformatted(state);
        ImGui::PopID();
      }
      ImGui::EndTable();
    }
  }

  if (inlineDetails) {
    if (sideBySide)
      ImGui::SameLine();
    const float detailHeight = sideBySide ? bodyHeight : std::max(rowHeight, ImGui::GetContentRegionAvail().y);
    if (ImGui::BeginChild("##DiagnosticsPassDetails", {0.0f, detailHeight}, ImGuiChildFlags_Borders))
      drawDetails();
    ImGui::EndChild();
  }

  if (openDetails)
    ImGui::OpenPopup("##DiagnosticsPassDetailsPopup");
  if (ImGui::IsPopupOpen("##DiagnosticsPassDetailsPopup")) {
    const auto size = ImGui::GetMainViewport()->WorkSize;
    const float maxWidth = std::max(1.0f, std::min(420.0f * style.FontScaleDpi, size.x));
    const float minWidth = std::min(260.0f * style.FontScaleDpi, maxWidth);
    ImGui::SetNextWindowSizeConstraints({minWidth, 0.0f}, {maxWidth, std::max(1.0f, size.y)});
    if (ImGui::BeginPopup("##DiagnosticsPassDetailsPopup")) {
      drawDetails();
      ImGui::EndPopup();
    }
  }
}

void GuiManager::drawRendererDiagnosticsAssets() {
  assetStreamingDetailsOpen_ = true;
  int overlay = static_cast<int>(assetStreamingOverlay_);
  ImGui::TextUnformatted("Viewport markers");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::Combo("##StreamingMarkers", &overlay, "Off\0Geometry LOD\0Texture residency\0"))
    assetStreamingOverlay_ = static_cast<renderer::AssetStreamingOverlay>(overlay);

  const auto &summary = assetStreamingSummary_;
  constexpr double mib = 1024.0 * 1024.0;
  constexpr double kib = 1024.0;
  const auto memory = [](const char *label, uint64_t used, uint64_t peak, uint64_t limit) {
    ImGui::TextUnformatted(label);
    if (limit) {
      ImGui::TextWrapped("%.2f / %.2f MiB (peak %.2f)", used / mib, limit / mib, peak / mib);
      ImGui::ProgressBar(static_cast<float>(double(used) / double(limit)),
                         ImVec2(-FLT_MIN, 4.0f * ImGui::GetStyle().FontScaleDpi), "");
    } else {
      ImGui::TextWrapped("%.2f MiB (peak %.2f)", used / mib, peak / mib);
    }
  };
  ImGui::SeparatorText("Memory and transfers");
  memory("Resident assets", summary.budget.used.residentBytes, summary.budget.peak.residentBytes,
         summary.budget.limits.residentBytes);
  memory("Staging", summary.budget.used.uploadBytes, summary.budget.peak.uploadBytes,
         summary.budget.limits.uploadBytes);
  if (summary.geometryPendingBytes || summary.texturePendingBytes)
    ImGui::TextWrapped("Copy remaining  Geometry %.1f KiB / Textures %.1f KiB",
                       summary.geometryPendingBytes / kib, summary.texturePendingBytes / kib);
  ImGui::TextWrapped("Peak copy per frame  Geometry %.1f KiB / Textures %.1f KiB",
                     summary.geometryPeakCopyBytes / kib, summary.texturePeakCopyBytes / kib);
  ImGui::Text("Derived asset cache  %s", summary.assetCacheEnabled ? "Enabled" : "Off");

  ImGui::SeparatorText("Geometry and textures");
  ImGui::TextWrapped("Triangles  %llu / %llu", static_cast<unsigned long long>(summary.submittedTriangles),
                     static_cast<unsigned long long>(summary.baseTriangles));
  ImGui::TextWrapped("LOD instances  %llu full / %llu reduced / %llu coarse",
                     static_cast<unsigned long long>(summary.geometryLevels[0]),
                     static_cast<unsigned long long>(summary.geometryLevels[1]),
                     static_cast<unsigned long long>(summary.geometryLevels[2]));
  ImGui::TextWrapped("Streamed images  %llu total / %llu fallback / %llu waiting",
                     static_cast<unsigned long long>(summary.textureImages),
                     static_cast<unsigned long long>(summary.textureFallbackImages),
                     static_cast<unsigned long long>(summary.textureWaitingImages));
  ImGui::TextWrapped("Texture changes  %llu promotions / %llu evictions",
                     static_cast<unsigned long long>(summary.texturePromotions),
                     static_cast<unsigned long long>(summary.textureEvictions));
}

void GuiManager::drawRendererDiagnosticsTiming() {
  const auto &telemetry = rendererDiagnosticsPausedTiming_ ? *rendererDiagnosticsPausedTiming_ : rendererTelemetry_;
  const auto &latest = telemetry.latest;
  if (!latest.valid) {
    ImGui::TextDisabled("Waiting for the first completed frame");
    return;
  }

  const float frameMs = TelemetryPhaseMs(latest, GuiRendererTelemetryPhase::Frame);
  const float gpuKnownMs = latest.timing.gpuKnownMs;
  const bool gpuMeasured = DiagnosticsHasGpuTiming(latest);
  const float density = ImGui::GetStyle().FontScaleDpi;
  const float available = ImGui::GetContentRegionAvail().x;
  const int columns = available >= 196.0f * density ? 2 : 1;
  if (ImGui::BeginTable("TimingSummary", columns, ImGuiTableFlags_SizingStretchSame)) {
    ImGui::TableNextColumn();
    ImGui::TextDisabled("CPU frame");
    ImGui::TextWrapped("%s", DiagnosticTiming(frameMs, frameMs > 0.0f).c_str());
    ImGui::TableNextColumn();
    ImGui::TextDisabled("CPU p95");
    if (telemetry.summary.frameCount > 0)
      ImGui::TextWrapped("%.3f ms", telemetry.summary.p95CpuFrameMs);
    else
      ImGui::TextDisabled("Unavailable");
    ImGui::EndTable();
  }

  ImGui::TextWrapped("CPU snapshot frame %llu  |  Image %u  |  Slot %u / %u",
              static_cast<unsigned long long>(latest.frameIndex),
              latest.imageIndex, latest.sync.frameSlot, latest.sync.maxFramesInFlight);
  ImGui::TextWrapped("Pending graphics submissions at submit  %s", latest.graphicsFramesInFlight
      ? std::to_string(*latest.graphicsFramesInFlight).c_str() : kDiagnosticUnavailable);

  ImGui::SeparatorText("Latest retired graphics frame");
  if (const auto &retired = telemetry.latestRetiredGraphics) {
    ImGui::TextWrapped("Submitted frame %llu  |  Result latency %llu %s",
        static_cast<unsigned long long>(retired->frameIndex),
        static_cast<unsigned long long>(retired->resultLatencyFrames),
        retired->resultLatencyFrames == 1 ? "frame" : "frames");
    ImGui::TextWrapped("GPU graphics span  %s", DiagnosticOptionalTiming(retired->gpuGraphicsMs).c_str());
    ImGui::TextWrapped("Measured GPU pass sum  %s", DiagnosticOptionalTiming(retired->gpuPassSumMs).c_str());
  } else if (latest.gpuProfiler.available) {
    ImGui::TextWrapped("Waiting for a retired graphics sample.");
  } else {
    ImGui::TextDisabled("Retired graphics timing unavailable");
  }

  if (!telemetry.history.empty()) {
    PlotDiagnosticsHistory("##CpuHistory", "CPU frame history (ms)", telemetry.history,
        &GuiRendererTelemetryHistorySample::cpuFrameMs,
        std::max({16.67f, telemetry.summary.maxCpuFrameMs, frameMs}), 68.0f * density);
    if (gpuMeasured || telemetry.summary.maxGpuKnownMs > 0.0f)
      PlotDiagnosticsHistory("##GpuHistory", "GPU timing at collection (ms)", telemetry.history,
          &GuiRendererTelemetryHistorySample::gpuKnownMs,
          std::max({1.0f, telemetry.summary.maxGpuKnownMs, gpuKnownMs}), 68.0f * density);
  }

  ImGui::TextWrapped("Collected GPU timing source  %s", latest.timing.gpuSource.empty() || latest.timing.gpuSource == "none"
                        ? kDiagnosticUnavailable : latest.timing.gpuSource.c_str());
  ImGui::TextWrapped("Passes timed  %u CPU / %u GPU", latest.graph.cpuTimedPasses,
                     latest.graph.gpuTimedPasses);
  ImGui::Text("GPU profiler: %s",
              latest.gpuProfiler.available ? "available" : "unavailable");
  if (latest.gpuProfiler.resultLatencyFrames > 0u) {
    ImGui::Text("Collected pass timing latency  %u %s",
                latest.gpuProfiler.resultLatencyFrames,
                latest.gpuProfiler.resultLatencyFrames == 1 ? "frame" : "frames");
  }
  if (!latest.gpuProfiler.status.empty()) {
    ImGui::TextWrapped("%s", latest.gpuProfiler.status.c_str());
  }
  if (gpuHardwareMonitor_ && ImGui::TreeNode("Live GPU hardware sensors###HardwareSensors")) {
    if (const auto sample = gpuHardwareMonitor_->trySnapshot()) {
      ImGui::TextWrapped("%s", container::renderer::gpuHardwareMonitorStatusText(sample->status).data());
      if (sample->pci) {
        const auto& pci = *sample->pci;
        ImGui::Text("Vulkan GPU PCI: %04x:%02x:%02x.%x", pci.domain, pci.bus, pci.device, pci.function);
      }
      if (const auto timing = container::renderer::gpuHardwareSampleTiming(*sample)) {
        const double ageSeconds = timing->age.count() / 1000.0;
        if (timing->stale) {
          ImGui::TextColored(ImVec4(1.0f, 0.68f, 0.22f, 1.0f),
                             "Stale sample (%.1f s old)", ageSeconds);
        } else {
          ImGui::TextDisabled("Sample age: %.1f s", ageSeconds);
        }
        ImGui::TextDisabled("Worker poll duration: %.3f ms", sample->pollMicroseconds / 1000.0);
      }
      if (sample->status == container::renderer::GpuHardwareMonitorStatus::Available) {
        const auto reading = [](const char* label, std::optional<double> value, const char* unit) {
          if (value) ImGui::Text("%s: %.1f %s", label, *value, unit);
          else ImGui::TextDisabled("%s: unavailable", label);
        };
        reading("GPU utilization", sample->utilizationPercent, "%");
        if (sample->usedMemoryBytes && sample->totalMemoryBytes) {
          constexpr double bytesPerMiB = 1024.0 * 1024.0;
          ImGui::Text("Driver memory: %.1f / %.1f MiB",
                      double(*sample->usedMemoryBytes) / bytesPerMiB,
                      double(*sample->totalMemoryBytes) / bytesPerMiB);
        } else {
          ImGui::TextDisabled("Driver memory: unavailable");
        }
        reading("Graphics clock", sample->graphicsClockMHz, "MHz");
        reading("Memory clock", sample->memoryClockMHz, "MHz");
        reading("Temperature", sample->temperatureCelsius, "C");
        reading("Power", sample->powerMilliwatts.transform([](auto mw) { return mw / 1000.0; }), "W");
      }
    } else {
      ImGui::TextDisabled("Publishing hardware readings");
    }
    ImGui::TreePop();
  }
  ImGui::TextWrapped("Swapchain: %ux%u, %u images", latest.resources.swapchainWidth,
              latest.resources.swapchainHeight,
              latest.resources.swapchainImageCount);
  if (latest.sync.serializedConcurrency) {
    ImGui::TextColored(ImVec4(1.0f, 0.68f, 0.22f, 1.0f),
                       "Concurrency: serialized");
    if (!latest.sync.concurrencyReason.empty()) {
      ImGui::TextWrapped("%s", latest.sync.concurrencyReason.c_str());
    }
  } else {
    ImGui::TextWrapped("Concurrency: current frame fence");
  }

  if (ImGui::CollapsingHeader("CPU phases", ImGuiTreeNodeFlags_DefaultOpen)) {
    const bool showPercentage = available >= 245.0f * density;
    if (ImGui::BeginTable("TelemetryCpuPhases", showPercentage ? 3 : 2,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
      ImGui::TableSetupColumn("Phase");
      ImGui::TableSetupColumn("CPU ms");
      if (showPercentage)
        ImGui::TableSetupColumn("Frame %");
      ImGui::TableHeadersRow();
      for (const auto &[phase, label] : kDiagnosticsCpuPhases) {
        const float phaseMs = TelemetryPhaseMs(latest, phase);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", label);
        ImGui::TableNextColumn();
        ImGui::Text("%.3f", phaseMs);
        if (showPercentage) {
          ImGui::TableNextColumn();
          ImGui::Text("%.1f%%", PercentOf(phaseMs, frameMs));
        }
      }
      ImGui::EndTable();
    }
  }

  if (ImGui::CollapsingHeader("Workload and culling",
                              ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::TextWrapped("Objects: %u / capacity %u", latest.workload.objectCount,
                latest.resources.objectBufferCapacity);
    ImGui::TextWrapped("Draws: %u total, %u opaque, %u transparent",
                latest.workload.totalDrawCount, latest.workload.opaqueDrawCount,
                latest.workload.transparentDrawCount);
    ImGui::Text("OIT nodes: %u", latest.resources.oitNodeCapacity);
    if (latest.resources.oitStorageRangeLimited)
      ImGui::TextWrapped("Transparency storage is limited by the GPU buffer range.");
    if (latest.resources.oitPoolOverflowed)
      ImGui::TextWrapped("Transparency exceeded the node pool. Some fragments were dropped.");
    if (latest.resources.clusteredLightingFallback)
      ImGui::TextWrapped("Clustered lighting unavailable at this resolution. Using up to %u fullscreen point lights.",
                  kMaxDeferredPointLights);

    const uint32_t frustumCulled =
        latest.culling.inputCount >= latest.culling.frustumPassedCount
            ? latest.culling.inputCount - latest.culling.frustumPassedCount
            : 0u;
    const uint32_t occlusionCulled =
        latest.culling.frustumPassedCount >= latest.culling.occlusionPassedCount
            ? latest.culling.frustumPassedCount -
                  latest.culling.occlusionPassedCount
            : 0u;
    ImGui::Separator();
    ImGui::Text("Culling");
    ImGui::Text("Input: %u", latest.culling.inputCount);
    ImGui::Text("Frustum passed: %u, culled: %u",
                latest.culling.frustumPassedCount, frustumCulled);
    ImGui::Text("Occlusion passed: %u, culled: %u",
                latest.culling.occlusionPassedCount, occlusionCulled);

    ImGui::Separator();
    ImGui::Text("Lighting");
    ImGui::Text("Submitted lights: %u", latest.lightCulling.submittedLights);
    ImGui::Text("Active clusters: %u / %u", latest.lightCulling.activeClusters,
                latest.lightCulling.totalClusters);
    ImGui::Text("Max lights per cluster: %u",
                latest.lightCulling.maxLightsPerCluster);
    ImGui::Text("Dropped light refs: %u",
                latest.lightCulling.droppedLightReferences);
    ImGui::Text("Cluster cull GPU: %.3f ms", latest.lightCulling.clusterCullMs);
    ImGui::Text("Clustered lighting GPU: %.3f ms",
                latest.lightCulling.clusteredLightingMs);
  }

  if (ImGui::CollapsingHeader("Synchronization")) {
    ImGui::Text(
        "Wait for frame: %.3f ms",
        TelemetryPhaseMs(latest, GuiRendererTelemetryPhase::WaitForFrame));
    ImGui::Text(
        "Image fence wait: %.3f ms",
        TelemetryPhaseMs(latest, GuiRendererTelemetryPhase::ImageFenceWait));
    ImGui::Text(
        "Acquire image: %.3f ms",
        TelemetryPhaseMs(latest, GuiRendererTelemetryPhase::AcquireImage));
    ImGui::Text("Present: %.3f ms",
                TelemetryPhaseMs(latest, GuiRendererTelemetryPhase::Present));
    ImGui::Text(
        "Swapchain recreates: %llu",
        static_cast<unsigned long long>(latest.sync.swapchainRecreateCount));
    ImGui::Text(
        "Device wait idle calls: %llu",
        static_cast<unsigned long long>(latest.sync.deviceWaitIdleCount));
  }
}

bool GuiManager::isCapturingInput() const {
  return isCapturingMouse() || isCapturingKeyboard();
}

bool GuiManager::isCapturingMouse() const {
  if (!initialized_)
    return false;
  const ImGuiIO &io = ImGui::GetIO();
  return io.WantCaptureMouse;
}

bool GuiManager::isCapturingKeyboard() const {
  if (!initialized_)
    return false;
  const auto &gui = *ImGui::GetCurrentContext();
  // A mouse-focused panel alone must not steal the viewport's keyboard.
  return gui.IO.WantTextInput || gui.ActiveId != 0 || gui.OpenPopupStack.Size != 0 ||
      (gui.IO.NavActive && (gui.NavCursorVisible || gui.NavWindowingTarget != nullptr));
}

void GuiManager::setWireframeCapabilities(bool supported,
                                          bool rasterModeSupported,
                                          bool wideLineSupported,
                                          bool lineListWideLinesSupported) {
  wireframeSupported_ = supported;
  wireframeRasterModeSupported_ = supported && rasterModeSupported;
  wireframeWideLineSupported_ = wideLineSupported;
  lineListWideLinesSupported_ = lineListWideLinesSupported;
  if (!wireframeSupported_) {
    wireframeSettings_.enabled = false;
  }
  if (!wireframeWideLineSupported_) {
    wireframeSettings_.lineWidth = 1.0f;
  }
}

void GuiManager::setCullStats(uint32_t total, uint32_t frustumPassed,
                              uint32_t occlusionPassed) {
  cullStatsTotal_ = total;
  cullStatsFrustum_ = frustumPassed;
  cullStatsOcclusion_ = occlusionPassed;
}

void GuiManager::setLightCullingStats(
    const container::gpu::LightCullingStats &stats) {
  lightCullingStats_ = stats;
}

void GuiManager::setRendererTelemetry(
    const container::renderer::RendererTelemetryView &telemetry) {
  rendererTelemetry_ = GuiRendererTelemetry(telemetry);
}

void GuiManager::setLightingSettings(
    const container::gpu::LightingSettings &settings) {
  lightingSettings_ = settings;
}

void GuiManager::setFreezeCulling(bool frozen) { freezeCulling_ = frozen; }

void GuiManager::setBloomSettings(bool enabled, float threshold, float knee,
                                  float intensity, float radius) {
  bloomEnabled_ = enabled;
  bloomThreshold_ = threshold;
  bloomKnee_ = knee;
  bloomIntensity_ = intensity;
  bloomRadius_ = radius;
}

void GuiManager::setRenderPassList(
    const std::vector<RenderPassToggle> &passes) {
  // Effective telemetry follows each publication. The UI owns only the user's
  // enable request, and a protected pass always stays enabled.
  auto updated = passes;
  for (auto &pass : updated) {
    if (pass.locked) {
      pass.enabled = true;
      continue;
    }
    const auto existing = std::ranges::find_if(renderPassToggles_, [&](const auto &oldPass) {
      return SameRenderPass(oldPass, pass.passId, pass.name);
    });
    if (existing != renderPassToggles_.end())
      pass.enabled = existing->enabled;
  }
  renderPassToggles_ = std::move(updated);
}

void GuiManager::ensureInitialized() const {
  if (!initialized_) {
    throw std::runtime_error("GuiManager used before initialization");
  }
}

} // namespace container::ui
