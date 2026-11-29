#include "Container/renderer/bim/BimDrawingExport.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string_view>

namespace container::renderer {
namespace {

[[nodiscard]] std::string EscapeXml(std::string_view value) {
  std::string escaped{};
  escaped.reserve(value.size());
  for (const char ch : value) {
    switch (ch) {
    case '&':
      escaped += "&amp;";
      break;
    case '<':
      escaped += "&lt;";
      break;
    case '>':
      escaped += "&gt;";
      break;
    case '"':
      escaped += "&quot;";
      break;
    case '\'':
      escaped += "&apos;";
      break;
    default:
      escaped.push_back(ch);
      break;
    }
  }
  return escaped;
}

[[nodiscard]] float projectLegacyAxis(double position, double center,
                                      double modelUnitsPerPaperMm) {
  const double projected = center +
      (std::isfinite(position) ? position : 0.0) / modelUnitsPerPaperMm;
  if (!std::isfinite(projected) ||
      projected > static_cast<double>(std::numeric_limits<float>::max()) ||
      projected < static_cast<double>(std::numeric_limits<float>::lowest())) {
    return static_cast<float>(center);
  }
  return static_cast<float>(projected);
}

[[nodiscard]] std::string_view drawingModeName(BimDrawingExportMode mode) {
  switch (mode) {
  case BimDrawingExportMode::Plan: return "plan";
  case BimDrawingExportMode::Elevation: return "elevation";
  case BimDrawingExportMode::Section: return "section";
  }
  return {};
}

[[nodiscard]] bool finitePoint(const glm::dvec3 &point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

[[nodiscard]] bool orthonormalAxes(const BimDrawingExportProjection &projection) {
  constexpr double tolerance = 1e-6;
  const auto &right = projection.right;
  const auto &up = projection.up;
  return std::abs(glm::dot(right, right) - 1.0) <= tolerance &&
         std::abs(glm::dot(up, up) - 1.0) <= tolerance &&
         std::abs(glm::dot(right, up)) <= tolerance;
}

[[nodiscard]] glm::dvec2 projectToPaper(const glm::dvec3 &point,
                                       const BimDrawingExportProjection &projection,
                                       const glm::dvec2 &center,
                                       double paperMmPerModelUnit) {
  const auto local = point - projection.origin;
  // SVG Y increases down the sheet, opposite the drawing's up axis.
  return center + paperMmPerModelUnit *
      glm::dvec2(glm::dot(local, projection.right), -glm::dot(local, projection.up));
}

[[nodiscard]] bool clipToPaper(glm::dvec2 &a, glm::dvec2 &b, const glm::dvec2 &size) {
  if (!std::isfinite(a.x) || !std::isfinite(a.y) ||
      !std::isfinite(b.x) || !std::isfinite(b.y)) {
    return false;
  }
  double enter = 0.0;
  double leave = 1.0;
  const glm::dvec2 delta = b - a;
  for (glm::length_t axis = 0; axis < 2; ++axis) {
    if (!std::isfinite(delta[axis])) {
      return false;
    }
    if (delta[axis] == 0.0) {
      if (a[axis] < 0.0 || a[axis] > size[axis]) {
        return false;
      }
      continue;
    }
    const auto [first, last] =
        std::minmax({-a[axis] / delta[axis], (size[axis] - a[axis]) / delta[axis]});
    enter = std::max(enter, first);
    leave = std::min(leave, last);
    if (enter >= leave) {
      return false;
    }
  }
  // Keep boundary coordinates inside the sheet after interpolation rounding.
  b = glm::clamp(a + leave * delta, glm::dvec2{0.0}, size);
  a = glm::clamp(a + enter * delta, glm::dvec2{0.0}, size);
  constexpr double minimumLengthMm = 1e-6;
  return glm::dot(b - a, b - a) > minimumLengthMm * minimumLengthMm;
}

[[nodiscard]] int ColorByte(float component) {
  if (!std::isfinite(component)) {
    return 0;
  }
  const float clamped = std::clamp(component, 0.0f, 1.0f);
  return static_cast<int>(std::lround(clamped * 255.0f));
}

} // namespace

std::string ExportBimDrawingSvg(const BimDrawingExportRequest &request,
                                std::string *diagnostic) {
  if (diagnostic) {
    diagnostic->clear();
  }
  const auto fail = [diagnostic](std::string_view message) {
    if (diagnostic) {
      *diagnostic = message;
    }
    return std::string{};
  };
  if (request.paperWidthMm <= 0.0f || request.paperHeightMm <= 0.0f ||
      !std::isfinite(request.paperWidthMm) ||
      !std::isfinite(request.paperHeightMm)) {
    return fail("Paper width and height must be positive, finite millimetre values.");
  }

  const auto &projection = request.projection;
  std::string_view modeName;
  double paperMmPerModelUnit = 0.0;
  if (projection) {
    modeName = drawingModeName(projection->mode);
    if (modeName.empty() || !finitePoint(projection->origin) ||
        !orthonormalAxes(*projection)) {
      return fail("Drawing export requires a valid view, finite origin, and orthonormal drawing axes.");
    }
    if (!std::isfinite(projection->metersPerModelUnit) ||
        projection->metersPerModelUnit <= 0.0) {
      return fail("Model length units are unavailable. Set a positive metres-per-model-unit value to establish the paper scale.");
    }
    if (!std::isfinite(projection->scaleDenominator) || projection->scaleDenominator <= 0.0) {
      return fail("Enter a positive, finite denominator for the drawing scale.");
    }
    paperMmPerModelUnit = (projection->metersPerModelUnit / projection->scaleDenominator) * 1000.0;
    if (!std::isfinite(paperMmPerModelUnit) || paperMmPerModelUnit <= 0.0) {
      return fail("The model length units and drawing scale exceed the supported conversion range.");
    }
  } else if (!std::isfinite(request.modelUnitsPerPaperMm) || request.modelUnitsPerPaperMm <= 0.0f) {
    return fail("Enter a positive, finite model-units-per-paper-millimetre value.");
  }

  const glm::dvec2 paperSize{request.paperWidthMm, request.paperHeightMm};
  const glm::dvec2 center = paperSize * 0.5;
  std::ostringstream svg{};
  svg.imbue(std::locale::classic());
  if (projection) {
    svg << std::defaultfloat
        << std::setprecision(std::numeric_limits<float>::max_digits10);
  } else {
    svg << std::fixed << std::setprecision(3);
  }
  svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\""
      << request.paperWidthMm << "mm\" height=\"" << request.paperHeightMm
      << "mm\" viewBox=\"0 0 " << request.paperWidthMm << ' '
      << request.paperHeightMm << "\"";
  if (projection) {
    svg << " overflow=\"hidden\" data-view=\"" << modeName
        << "\" data-scale-denominator=\"" << std::defaultfloat
        << std::setprecision(std::numeric_limits<double>::max_digits10)
        << projection->scaleDenominator << "\" data-meters-per-model-unit=\""
        << projection->metersPerModelUnit << "\"";
  }
  svg << ">\n";
  svg << "  <title>" << EscapeXml(request.title) << "</title>\n";
  if (projection) {
    svg << "  <desc>" << EscapeXml(request.viewName.empty() ? modeName : request.viewName)
        << " at 1:" << std::setprecision(12) << projection->scaleDenominator << "</desc>\n";
    svg << std::fixed << std::setprecision(6);
  } else {
    svg << "  <desc>View: " << EscapeXml(request.viewName)
        << "; model units per paper mm: " << request.modelUnitsPerPaperMm
        << "</desc>\n";
  }

  bool wroteLine = false;
  for (const BimDrawingExportLine &line : request.lines) {
    glm::dvec2 a;
    glm::dvec2 b;
    if (projection) {
      a = projectToPaper(line.a, *projection, center, paperMmPerModelUnit);
      b = projectToPaper(line.b, *projection, center, paperMmPerModelUnit);
      if (!clipToPaper(a, b, paperSize)) {
        continue;
      }
    } else {
      a = {projectLegacyAxis(line.a.x, center.x, request.modelUnitsPerPaperMm),
           projectLegacyAxis(-line.a.z, center.y, request.modelUnitsPerPaperMm)};
      b = {projectLegacyAxis(line.b.x, center.x, request.modelUnitsPerPaperMm),
           projectLegacyAxis(-line.b.z, center.y, request.modelUnitsPerPaperMm)};
    }
    const float lineWidthMm =
        std::max(std::isfinite(line.lineWidthMm) ? line.lineWidthMm : 0.0f,
                 0.05f);
    svg << "  <line x1=\"" << a.x << "\" y1=\"" << a.y
        << "\" x2=\"" << b.x << "\" y2=\"" << b.y << "\" stroke=\"rgb("
        << ColorByte(line.color.r) << ',' << ColorByte(line.color.g) << ','
        << ColorByte(line.color.b) << ")\" stroke-width=\"" << lineWidthMm;
    // An explicit scale maps one SVG user unit to one millimetre of paper.
    if (!projection) {
      svg << "mm";
    }
    svg << "\" fill=\"none\" data-layer=\"" << EscapeXml(line.layer) << "\" />\n";
    wroteLine = true;
  }
  if (projection && !wroteLine) {
    return fail("No visible drawing linework intersects the sheet at this origin and scale.");
  }

  svg << "</svg>\n";
  return svg.str();
}

} // namespace container::renderer
