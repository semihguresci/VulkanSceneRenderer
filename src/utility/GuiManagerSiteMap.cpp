#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <exception>
#include <limits>
#include <utility>

namespace container::ui {

struct GuiManager::IfcSiteMapPanelState {
  bool focus{};
  std::optional<util::SiteFrame> frame;
  std::string workspacePath;
  std::optional<std::array<double, 4>> fitBounds;
  std::optional<std::array<double, 2>> previousPick;
  std::optional<glm::dvec4> panelBoundsNormalized;
  glm::dvec2 center{};
  double zoom{1.0};
  std::string path, name, crs, pickerError;
  util::SiteMapLayerSettings registration;
  std::string opacityLayer;
  int opacityPercent{100};
};

namespace {

constexpr const char* kSiteMapWindow = "Site Map";
constexpr ImU32 kMapBackdrop = IM_COL32(17, 23, 31, 255);
constexpr ImU32 kMapMarker = IM_COL32(255, 207, 112, 255);
constexpr ImU32 kMapLabel = IM_COL32(244, 249, 255, 245);
constexpr ImU32 kMapLabelBackground = IM_COL32(14, 21, 29, 220);
constexpr ImU32 kMapTerrainOutline = IM_COL32(165, 206, 176, 200);

glm::dvec2 mapPoint(const std::array<double, 2>& eastNorth) {
  return {eastNorth[0], eastNorth[1]};
}

std::optional<std::array<double, 4>> mapContentBounds(const IfcSiteMapUiState& map) {
  const double infinity = std::numeric_limits<double>::infinity();
  std::array extents{infinity, infinity, -infinity, -infinity};
  const auto include = [&](const std::array<double, 2>& point) {
    if (!std::isfinite(point[0]) || !std::isfinite(point[1])) return;
    extents[0] = std::min(extents[0], point[0]);
    extents[1] = std::min(extents[1], point[1]);
    extents[2] = std::max(extents[2], point[0]);
    extents[3] = std::max(extents[3], point[1]);
  };
  if (map.boundsMetres) {
    const auto& bounds = *map.boundsMetres;
    include({bounds[0], bounds[1]});
    include({bounds[2], bounds[3]});
  }
  for (const auto& outline : map.terrainOutlines) {
    for (const auto& point : outline) include(point);
  }
  if (!std::isfinite(extents[2] - extents[0]) || !std::isfinite(extents[3] - extents[1]))
    return std::nullopt;
  return extents;
}

glm::dvec2 mapBoundsCenter(const std::array<double, 4>& bounds) {
  return {std::lerp(bounds[0], bounds[2], 0.5), std::lerp(bounds[1], bounds[3], 0.5)};
}

struct MapProjection {
  ImRect screen;
  glm::dvec2 center;
  double pixelsPerMetre;

  [[nodiscard]] ImVec2 toScreen(glm::dvec2 en) const {
    const auto offset = (en - center) * pixelsPerMetre;
    const auto middle = screen.GetCenter();
    return {middle.x + static_cast<float>(offset.x), middle.y - static_cast<float>(offset.y)};
  }

  [[nodiscard]] glm::dvec2 toMap(ImVec2 point) const {
    const auto middle = screen.GetCenter();
    return center + glm::dvec2{point.x - middle.x, middle.y - point.y} / pixelsPerMetre;
  }
};

[[nodiscard]] double fitMapScale(const ImRect& screen, glm::dvec2 size) {
  return 0.91 * std::min(double(screen.GetWidth()) / std::max(1.0, size.x),
                          double(screen.GetHeight()) / std::max(1.0, size.y));
}

[[nodiscard]] MapProjection zoomMapAt(const MapProjection& map, ImVec2 pointer, double scale) {
  MapProjection result{map.screen, map.center, scale};
  result.center += map.toMap(pointer) - result.toMap(pointer);
  return result;
}

[[nodiscard]] double mapScaleLength(double maximumMetres) {
  const double magnitude = std::pow(10.0, std::floor(std::log10(maximumMetres)));
  const double ratio = maximumMetres / magnitude;
  return magnitude * (ratio >= 5.0 ? 5.0 : ratio >= 2.0 ? 2.0 : 1.0);
}

void drawNorthArrow(ImDrawList& draw, const ImRect& screen, float dpi) {
  const ImVec2 tip{screen.Max.x - 20.0f * dpi, screen.Min.y + 25.0f * dpi};
  draw.AddCircleFilled({tip.x, tip.y + 2.0f * dpi}, 13.0f * dpi, kMapLabelBackground);
  draw.AddTriangleFilled({tip.x, tip.y - 6.0f * dpi}, {tip.x - 4.0f * dpi, tip.y + 5.0f * dpi},
      {tip.x + 4.0f * dpi, tip.y + 5.0f * dpi}, kMapLabel);
  draw.AddText({tip.x - ImGui::CalcTextSize("N").x * 0.5f, tip.y - 22.0f * dpi}, kMapLabel, "N");
}

void drawMapScale(ImDrawList& draw, const MapProjection& map, float dpi) {
  const double width = std::min<double>(105.0f * dpi, 0.28f * map.screen.GetWidth());
  const double metres = mapScaleLength(width / map.pixelsPerMetre);
  const float pixels = static_cast<float>(metres * map.pixelsPerMetre);
  char unit[40];
  if (metres >= 1000.0) std::snprintf(unit, sizeof unit, "%.3g km", metres / 1000.0);
  else std::snprintf(unit, sizeof unit, "%.3g m", metres);
  const float textWidth = ImGui::CalcTextSize(unit).x;
  const float textHeight = ImGui::GetTextLineHeight();
  const auto screen = map.screen;
  const ImVec2 start{screen.Min.x + 13.0f * dpi, screen.Max.y - 13.0f * dpi};
  draw.AddRectFilled({start.x - 6.0f * dpi, start.y - textHeight - 10.0f * dpi},
      {start.x + std::max(pixels, textWidth) + 6.0f * dpi, start.y + 6.0f * dpi}, kMapLabelBackground, 4.0f * dpi);
  draw.AddText({start.x, start.y - textHeight - 4.0f * dpi}, kMapLabel, unit);
  draw.AddLine(start, {start.x + pixels, start.y}, kMapLabel, 1.5f * dpi);
  draw.AddLine({start.x, start.y - 3.5f * dpi}, start, kMapLabel, 1.5f * dpi);
  draw.AddLine({start.x + pixels, start.y - 3.5f * dpi}, {start.x + pixels, start.y}, kMapLabel, 1.5f * dpi);
}

void drawMapMarker(ImDrawList& draw, const MapProjection& map, glm::dvec2 en, float dpi) {
  const auto p = map.toScreen(en);
  if (!map.screen.Contains(p)) return;
  draw.AddCircle(p, 8.0f * dpi, kMapLabelBackground, 0, 4.0f * dpi);
  draw.AddCircle(p, 8.0f * dpi, kMapMarker, 0, 1.8f * dpi);
  draw.AddCircleFilled(p, 2.4f * dpi, kMapMarker);
}

std::optional<IfcSiteMapLocate> drawMapCanvas(const IfcSiteMapUiState& state,
    const std::array<double, 4>& bounds, glm::dvec2& center, double& zoom,
    std::optional<std::array<double, 2>>& previousPick, ImVec2 size, bool canPick) {
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const ImVec2 start = ImGui::GetCursorScreenPos();
  const ImRect screen(start, {start.x + size.x, start.y + size.y});
  const double fit = fitMapScale(screen, {bounds[2] - bounds[0], bounds[3] - bounds[1]});
  MapProjection map{screen, center, fit * zoom};
  const auto pick = state.pick ? std::optional{state.pick->selection.eastNorthMetres} : std::nullopt;
  if (pick != previousPick && pick && !screen.Contains(map.toScreen(mapPoint(*pick))))
    map.center = mapPoint(*pick);
  previousPick = pick;

  const bool activated = ImGui::InvisibleButton("##SiteMapCanvas", size,
      ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
  ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
  const ImGuiIO& io = ImGui::GetIO();
  const bool hovered = ImGui::IsItemHovered();
  if (hovered && io.MouseWheel != 0.0f) {
    zoom = std::clamp(zoom * std::exp2(0.26 * io.MouseWheel), 0.25, 1024.0);
    map = zoomMapAt(map, io.MousePos, fit * zoom);
  }
  if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
    map.center -= glm::dvec2{io.MouseDelta.x, -io.MouseDelta.y} / map.pixelsPerMetre;
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
  }
  center = map.center;

  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(screen.Min, screen.Max, kMapBackdrop, 4.0f * dpi);
  draw->PushClipRect(screen.Min, screen.Max, true);
  if (state.textureId && state.boundsMetres) {
    const auto& tile = *state.boundsMetres;
    draw->AddImage(static_cast<ImTextureID>(state.textureId),
        map.toScreen({tile[0], tile[3]}), map.toScreen({tile[2], tile[1]}));
  }
  for (const auto& outline : state.terrainOutlines) {
    std::array<ImVec2, 4> points;
    std::ranges::transform(outline, points.begin(), [&](const auto& corner) { return map.toScreen(mapPoint(corner)); });
    draw->AddPolyline(points.data(), static_cast<int>(points.size()), kMapLabelBackground, 3.0f * dpi, ImDrawFlags_Closed);
    draw->AddPolyline(points.data(), static_cast<int>(points.size()), kMapTerrainOutline, 1.0f * dpi, ImDrawFlags_Closed);
  }
  if (pick) drawMapMarker(*draw, map, mapPoint(*pick), dpi);
  drawNorthArrow(*draw, screen, dpi);
  drawMapScale(*draw, map, dpi);
  if (hovered && screen.GetWidth() >= 238.0f * dpi) {
    const auto en = map.toMap(io.MousePos);
    char coordinates[80];
    std::snprintf(coordinates, sizeof coordinates, "E %.3f  N %.3f m", en.x, en.y);
    const auto text = ImGui::CalcTextSize(coordinates);
    const ImVec2 location{screen.Max.x - text.x - 12.0f * dpi, screen.Max.y - text.y - 10.0f * dpi};
    if (location.x >= screen.Min.x + 135.0f * dpi) {
      draw->AddRectFilled({location.x - 6.0f * dpi, location.y - 3.0f * dpi},
          {location.x + text.x + 6.0f * dpi, location.y + text.y + 3.0f * dpi}, kMapLabelBackground, 4.0f * dpi);
      draw->AddText(location, kMapLabel, coordinates);
    }
  }
  draw->PopClipRect();
  draw->AddRect(screen.Min, screen.Max, ImGui::GetColorU32(ImGuiCol_Border), 4.0f * dpi);

  if (!canPick || !activated || !ImGui::IsMouseReleased(ImGuiMouseButton_Left)) return std::nullopt;
  const auto en = map.toMap(io.MousePos);
  return IfcSiteMapLocate{.eastNorthMetres = {en.x, en.y},
      .toleranceMetres = std::clamp(7.0 * dpi / map.pixelsPerMetre, 0.0, 25.0)};
}

bool mapButtonsFit(const char* first, const char* second) {
  const auto& style = ImGui::GetStyle();
  const float width = ImGui::CalcTextSize(first).x + ImGui::CalcTextSize(second).x +
      4.0f * style.FramePadding.x + style.ItemSpacing.x;
  return ImGui::GetContentRegionAvail().x >= width;
}

bool mapInput(const char* label, const char* hint, std::string& value) {
  ImGui::PushID(label);
  ImGui::TextUnformatted(label);
  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool edited = ImGui::InputTextWithHint("##Value", hint, &value);
  ImGui::PopID();
  return edited;
}

void drawMapPick(const IfcSiteMapPickUi& pick) {
  ImGui::SeparatorText("Located point");
  const auto& en = pick.selection.eastNorthMetres;
  ImGui::TextWrapped("E %.12g m   N %.12g m", en[0], en[1]);
  if (!pick.terrainStatus.empty()) ImGui::TextWrapped("Elevation  %s", pick.terrainStatus.c_str());
  if (pick.elevationMetres) {
    ImGui::TextWrapped("%s  %.9g m", pick.elevationQualified ? "Height" : "Working height",
        *pick.elevationMetres);
  }
  if (!pick.terrainLayerName.empty()) ImGui::TextWrapped("Terrain source  %s", pick.terrainLayerName.c_str());
  if (!pick.imageryStatus.empty()) ImGui::TextWrapped("Imagery  %s", pick.imageryStatus.c_str());
  if (!pick.imageryName.empty()) ImGui::TextWrapped("%s", pick.imageryName.c_str());
  if (pick.imagePixel) ImGui::TextWrapped("Source pixel  col %u, row %u", (*pick.imagePixel)[0], (*pick.imagePixel)[1]);
  if (!pick.featureName.empty()) ImGui::TextWrapped("%s / %s", pick.featureLayer.c_str(), pick.featureName.c_str());
  if (pick.regionalGeology) ImGui::TextUnformatted("Regional geology context");
  if (!pick.attributes.empty() && ImGui::TreeNodeEx("Attributes", ImGuiTreeNodeFlags_DefaultOpen)) {
    for (const auto& [key, value] : pick.attributes)
      ImGui::TextWrapped("%s  %s", key.c_str(), value.c_str());
    ImGui::TreePop();
  }
}

} // namespace

void GuiManager::openIfcSiteMap() {
  ifcSiteMapVisible_ = true;
  if (!ifcSiteMapPanel_) ifcSiteMapPanel_ = std::make_shared<IfcSiteMapPanelState>();
  ifcSiteMapPanel_->focus = true;
}

std::optional<glm::dvec4> GuiManager::ifcSiteMapPanelFramebufferBounds(glm::dvec2 extent) const {
  if (!ifcSiteMapVisible_ || !ifcSiteMapPanel_ || !ifcSiteMapPanel_->panelBoundsNormalized) return std::nullopt;
  return *ifcSiteMapPanel_->panelBoundsNormalized * glm::dvec4(extent, extent);
}

void GuiManager::drawIfcSiteMap(const GuiPanelBounds& workArea) {
  if (!ifcSiteMapPanel_) return;
  auto& local = *ifcSiteMapPanel_;
  local.panelBoundsNormalized.reset();
  if (!initialized_ || !imguiFrameOpen_ || !ifcSiteMapVisible_) return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto panel = constrainGuiPanelToWorkArea(workArea.position, workArea.size,
      {workArea.position + glm::vec2(20.0f, 30.0f) * dpi, glm::vec2(720.0f, 550.0f) * dpi});
  ImGui::SetNextWindowPos({panel.position.x, panel.position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({panel.size.x, panel.size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(local.focus, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kSiteMapWindow, &ifcSiteMapVisible_)) {
    ImGui::End();
    return;
  }
  // Map requests are consumed before the next ImGui frame. Save the actual panel rectangle while drawing.
  const auto* viewport = ImGui::GetMainViewport();
  const auto position = ImGui::GetWindowPos();
  const auto size = ImGui::GetWindowSize();
  const ImVec2 end{position.x + size.x, position.y + size.y};
  if (ImGui::GetWindowViewport() == viewport &&
      ImRect(position, end).Overlaps(static_cast<const ImGuiViewportP*>(viewport)->GetMainRect())) {
    local.panelBoundsNormalized = measurementRegionFramebufferBounds(
        {{position.x, position.y}, {size.x, size.y}}, glm::dvec2(1.0));
  }

  const auto& state = ifcSourcesUiState_;
  if (!state.site) {
    ImGui::TextWrapped("Set a site frame to open the map.");
    if (ImGui::Button("Open IFC Sources")) openIfcSources();
    local.frame.reset();
    ImGui::End();
    return;
  }
  const auto& frame = state.site->frame;
  if (local.frame != frame || local.workspacePath != state.workspacePath) {
    local.frame = frame;
    local.workspacePath = state.workspacePath;
    local.fitBounds.reset();
    local.previousPick.reset();
    local.path.clear();
    local.name.clear();
    local.pickerError.clear();
    local.crs = frame.horizontalReference;
    local.registration = {};
    local.opacityLayer.clear();
  }
  const auto& map = state.siteMap;
  const auto contentBounds = mapContentBounds(map);
  if (contentBounds && !local.fitBounds) {
    local.fitBounds = contentBounds;
    local.center = mapBoundsCenter(*local.fitBounds);
    local.zoom = 1.0;
  }

  const auto drawCanvasAndPick = [&](float height) {
    ImGui::TextWrapped("%s  ·  Easting and northing in metres", frame.horizontalReference.c_str());
    ImGui::BeginDisabled(!contentBounds);
    if (ImGui::SmallButton("Fit map")) {
      local.fitBounds = contentBounds;
      local.center = mapBoundsCenter(*local.fitBounds);
      local.zoom = 1.0;
    }
    ImGui::EndDisabled();
    if (mapButtonsFit("Fit map", "Centre on pick")) ImGui::SameLine();
    ImGui::BeginDisabled(!map.pick);
    if (ImGui::SmallButton("Centre on pick")) local.center = mapPoint(map.pick->selection.eastNorthMetres);
    ImGui::EndDisabled();
    if (contentBounds) {
      const ImVec2 size{std::max(1.0f, ImGui::GetContentRegionAvail().x), height};
      const bool canPick = !state.busy && !ifcSourcesRequest_;
      if (const auto locate = drawMapCanvas(map, *local.fitBounds, local.center, local.zoom, local.previousPick, size, canPick))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::LocateSiteMap, .siteMapLocate = *locate});
      ImGui::TextWrapped("Scroll to zoom. Drag with the middle button to pan. Click to locate a point.");
    } else {
      ImGui::TextWrapped("Register a terrain crop or an overlay to show it on the map.");
    }
    if (!map.diagnostic.empty()) ImGui::TextWrapped("%s", map.diagnostic.c_str());
    if (!state.diagnostic.empty() && (state.busy || state.diagnosticIsError))
      ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (map.pick) drawMapPick(*map.pick);
  };

  const auto drawRegistration = [&] {
    if (!ImGui::TreeNode("Register overlay")) return;
    if (mapInput("Local file", "PNG or projected GeoJSON", local.path)) local.pickerError.clear();
    if (ImGui::SmallButton("Browse...")) {
      try {
        const auto* viewport = ImGui::GetMainViewport();
        if (auto path = PickNativeSiteMapPath(static_cast<GLFWwindow*>(viewport->PlatformHandle)))
          local.path = util::pathToUtf8(*path);
        local.pickerError.clear();
      } catch (const std::exception& error) {
        local.pickerError = error.what();
      }
    }
    if (!local.pickerError.empty()) ImGui::TextWrapped("%s", local.pickerError.c_str());
    mapInput("Layer name", "Optional", local.name);
    mapInput("Projected CRS", "EPSG code matching the site frame", local.crs);
    mapInput("Source date", "Optional, for example 2025-07-10", local.registration.sourceDate);
    mapInput("Source scale", "Optional, for example 1:5000", local.registration.sourceScale);

    const auto suffix = local.path.find_last_of("./\\");
    std::string extension;
    if (suffix != std::string::npos && local.path[suffix] == '.') {
      extension = local.path.substr(suffix);
      std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    const bool isImage = extension == ".png";
    const bool isVector = extension == ".geojson";
    if (isImage || !isVector) ImGui::TextWrapped("Place the matching .pgw world file beside the PNG.");
    if (isVector) {
      ImGui::Checkbox("Regional geology context", &local.registration.regionalGeology);
      ImGui::SetItemTooltip("Show surface-geology mapping in the Site Map.");
      auto& color = local.registration.color;
      float rgb[3]{color[0] / 255.0f, color[1] / 255.0f, color[2] / 255.0f};
      if (ImGui::ColorEdit3("Feature colour", rgb)) {
        for (size_t channel = 0; channel < color.size(); ++channel)
          color[channel] = static_cast<uint8_t>(std::lround(std::clamp(rgb[channel], 0.0f, 1.0f) * 255.0f));
      }
    }
    const auto reference = util::NormalizeSiteReference(local.crs);
    const bool matches = reference == util::NormalizeSiteReference(frame.horizontalReference);
    if (!matches) ImGui::TextWrapped("Reproject the file into %s before registering it.", frame.horizontalReference.c_str());
    ImGui::BeginDisabled((!isImage && !isVector) || !matches || state.site->layers.size() >= util::kMaxSiteLayers);
    if (ImGui::Button("Add layer")) {
      auto style = local.registration;
      style.regionalGeology = isVector && style.regionalGeology;
      queueIfcSourcesRequest({.command = IfcSourcesCommand::AddSiteLayer, .path = local.path,
          .siteLayer = util::SiteLayer{.name = local.name,
              .kind = isImage ? util::SiteLayerKind::Imagery : util::SiteLayerKind::Vector,
              .horizontalReference = reference, .map = std::move(style)}});
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
  };

  const auto drawLayers = [&] {
    ImGui::SeparatorText("Layers and legend");
    if (!map.terrainOutlines.empty()) {
      ImGui::ColorButton("##TerrainOutlineColour", ImGui::ColorConvertU32ToFloat4(kMapTerrainOutline), ImGuiColorEditFlags_NoTooltip);
      ImGui::SameLine();
      ImGui::TextUnformatted("Terrain footprint");
    }
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    drawRegistration();
    for (size_t i = map.layers.size(); i > 0; --i) {
      const auto& layer = map.layers[i - 1];
      const auto& settings = layer.settings;
      ImGui::PushID(layer.key.c_str());
      auto change = [&](util::SiteMapLayerSettings changed) {
        queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteMapLayer, .sourceKey = layer.key, .siteMapLayer = std::move(changed)});
      };
      bool visible = settings.visible;
      if (ImGui::Checkbox("##Visible", &visible)) {
        auto changed = settings;
        changed.visible = visible;
        change(std::move(changed));
      }
      ImGui::SetItemTooltip("Show layer");
      ImGui::SameLine();
      if (layer.kind == util::SiteLayerKind::Vector) {
        ImGui::ColorButton("##LayerColour", {settings.color[0] / 255.0f, settings.color[1] / 255.0f,
            settings.color[2] / 255.0f, 1.0f}, ImGuiColorEditFlags_NoTooltip);
        ImGui::SameLine();
      }
      const auto title = layer.name.empty() ? layer.key : layer.name;
      const bool expanded = ImGui::TreeNodeEx("Layer", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", title.c_str());
      ImGui::SetItemTooltip("%s", title.c_str());
      if (expanded) {
        ImGui::TextWrapped("%s", settings.regionalGeology ? "Regional geology context" :
            layer.kind == util::SiteLayerKind::Imagery ? "Orthophoto" : "Vector overlay");
        if (!layer.available) ImGui::TextWrapped("Layer unavailable");
        if (!layer.diagnostic.empty()) ImGui::TextWrapped("%s", layer.diagnostic.c_str());
        if (layer.kind == util::SiteLayerKind::Vector) ImGui::TextWrapped("%zu features", layer.featureCount);
        if (!settings.sourceDate.empty()) ImGui::TextWrapped("Source date  %s", settings.sourceDate.c_str());
        if (!settings.sourceScale.empty()) ImGui::TextWrapped("Source scale  %s", settings.sourceScale.c_str());
        int percent = local.opacityLayer == layer.key ? local.opacityPercent : static_cast<int>(std::lround(settings.opacity * 100.0));
        ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Opacity").x - ImGui::GetStyle().ItemInnerSpacing.x);
        if (ImGui::SliderInt("Opacity", &percent, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
          local.opacityLayer = layer.key;
          local.opacityPercent = percent;
        }
        if (local.opacityLayer == layer.key && ImGui::IsItemDeactivated()) {
          if (ImGui::IsItemDeactivatedAfterEdit()) {
            auto changed = settings;
            changed.opacity = local.opacityPercent / 100.0;
            change(std::move(changed));
          }
          local.opacityLayer.clear();
        }
        ImGui::BeginDisabled(i == map.layers.size());
        if (ImGui::SmallButton("Move up"))
          queueIfcSourcesRequest({.command = IfcSourcesCommand::MoveSiteMapLayer, .sourceKey = layer.key, .siteMapMove = 1});
        ImGui::EndDisabled();
        if (mapButtonsFit("Move up", "Move down")) ImGui::SameLine();
        ImGui::BeginDisabled(i == 1);
        if (ImGui::SmallButton("Move down"))
          queueIfcSourcesRequest({.command = IfcSourcesCommand::MoveSiteMapLayer, .sourceKey = layer.key, .siteMapMove = -1});
        ImGui::EndDisabled();
        if (ImGui::SmallButton("Remove layer"))
          queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteLayer, .sourceKey = layer.key});
        ImGui::TreePop();
      }
      ImGui::PopID();
    }
    ImGui::EndDisabled();
  };

  const auto available = ImGui::GetContentRegionAvail();
  if (available.x >= 580.0f * dpi) {
    const float sidebarWidth = std::clamp(available.x * 0.31f, 200.0f * dpi, 270.0f * dpi);
    if (ImGui::BeginChild("##SiteMapLayers", {sidebarWidth, 0.0f}, ImGuiChildFlags_Borders)) drawLayers();
    ImGui::EndChild();
    ImGui::SameLine();
    if (ImGui::BeginChild("##SiteMapPlan", {}, 0, ImGuiWindowFlags_AlwaysVerticalScrollbar))
      drawCanvasAndPick(std::max(120.0f * dpi, available.y - 126.0f * dpi));
    ImGui::EndChild();
  } else {
    drawCanvasAndPick(std::clamp(available.y * 0.6f, 140.0f * dpi, 350.0f * dpi));
    drawLayers();
  }
  ImGui::End();
}

} // namespace container::ui
