#pragma once

#include "Container/common/CommonMath.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace container::renderer {

struct BimDrawingExportLine {
  glm::dvec3 a{0.0};
  glm::dvec3 b{0.0};
  glm::vec3 color{0.0f};
  float lineWidthMm{0.18f};
  std::string layer{};
};

struct BimSiteSectionLine {
  // Station along the directed finite line, followed by project Y height, in metres.
  glm::dvec2 a{0.0};
  glm::dvec2 b{0.0};
  // Resolve against the same BIM scene revision that generated the section.
  uint32_t objectIndex{};
};

struct BimSiteSectionDrawing {
  std::vector<BimSiteSectionLine> lines;
  // Empty for a successful section, including one without intersections.
  std::string diagnostic;
};

enum class BimDrawingExportMode { Plan, Elevation, Section };

struct BimDrawingExportProjection {
  BimDrawingExportMode mode{BimDrawingExportMode::Plan};
  // The world-space point centered on the paper, and the unit drawing axes.
  glm::dvec3 origin{0.0};
  glm::dvec3 right{1.0, 0.0, 0.0};
  glm::dvec3 up{0.0, 0.0, 1.0};
  double metersPerModelUnit{};
  double scaleDenominator{50.0};
};

struct BimDrawingExportRequest {
  std::string title{};
  std::string viewName{};
  float paperWidthMm{297.0f};
  float paperHeightMm{210.0f};
  float modelUnitsPerPaperMm{50.0f};
  std::vector<BimDrawingExportLine> lines{};
  // Without an explicit projection, use the existing X/Z layout and
  // modelUnitsPerPaperMm setting.
  std::optional<BimDrawingExportProjection> projection{};
};

[[nodiscard]] std::string
ExportBimDrawingSvg(const BimDrawingExportRequest &request,
                    std::string *diagnostic = nullptr);

} // namespace container::renderer
