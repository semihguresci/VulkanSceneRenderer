#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/NeuralCaptureRegistration.h"
#include "Container/utility/NeuralCaptureSiteLayer.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SiteSectionGeology.h"
#include "Container/utility/SurveySection.h"

#include <glm/gtc/quaternion.hpp>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <format>
#include <iterator>
#include <limits>
#include <span>
#include <utility>

namespace container::ui {
namespace {

constexpr char kIfcSourcesWindow[] = "IFC Sources";
constexpr std::string_view kIfcWorkspaceExtension = ".vsrfederation";

bool HasSourceExtension(std::string_view path, std::string_view extension) {
  if (path.size() < extension.size()) return false;
  return std::ranges::equal(path.substr(path.size() - extension.size()), extension, [](char lhs, char rhs) {
    if (lhs >= 'A' && lhs <= 'Z') lhs = static_cast<char>(lhs + ('a' - 'A'));
    return lhs == rhs;
  });
}

std::optional<std::string> BrowseIfcSource(std::string &errorMessage) {
  try {
    auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
    if (const auto path = PickNativeModelPath(owner, NativeModelPickerMode::OpenModel)) {
      auto text = util::pathToUtf8(*path);
      if (HasSourceExtension(text, ".ifc")) {
        errorMessage.clear();
        return text;
      }
      errorMessage = "Choose an IFC (.ifc) file.";
    }
  } catch (const std::exception &error) {
    errorMessage = error.what();
  }
  return std::nullopt;
}

constexpr std::array kProjectAxes{"X", "Y", "Z"};
constexpr std::array kSiteAxes{"East", "North", "Height"};
constexpr std::array kNorthFirstAxes{"North", "East", "Height"};

bool EditIfcVector(const char *id, std::array<double, 3> &values,
                   const std::array<const char *, 3> &axes = kProjectAxes) {
  ImGui::PushID(id);
  bool edited{};
  if (ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 24.0f) {
    ImGui::SetNextItemWidth(-1.0f);
    edited = ImGui::InputScalarN("##XYZ", ImGuiDataType_Double, values.data(), 3, nullptr, nullptr, "%.15g");
  } else {
    for (size_t index = 0; index < axes.size(); ++index) {
      ImGui::SetNextItemWidth(-ImGui::CalcTextSize(axes[index]).x - ImGui::GetStyle().ItemInnerSpacing.x);
      edited |= ImGui::InputDouble(axes[index], &values[index], 0.0, 0.0, "%.15g");
    }
  }
  ImGui::PopID();
  return edited;
}

bool FiniteSitePoint(const util::SitePoint &point) {
  return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
}

bool HasSiteText(std::string_view text) {
  return text.find_first_not_of(" \r\t\n") != std::string_view::npos;
}

bool SiteTextInput(const char *label, std::string &value) {
  ImGui::TextWrapped("%s", label);
  ImGui::PushID(label);
  ImGui::SetNextItemWidth(-1.0f);
  const bool edited = ImGui::InputText("##Value", &value);
  ImGui::PopID();
  return edited;
}

void SiteNumberInput(const char *label, double &value) {
  ImGui::TextWrapped("%s", label);
  ImGui::PushID(label);
  ImGui::SetNextItemWidth(-1.0f);
  ImGui::InputDouble("##Value", &value, 0.0, 0.0, "%.15g");
  ImGui::PopID();
}

constexpr std::array kSiteLayerNames{"Terrain", "Imagery", "Survey"};
constexpr std::array kSiteAxisLabels{"Easting, northing, height", "Northing, easting, height"};
constexpr std::array kTerrainRoleNames{"Ground (DTM)", "Surface (DSM)"};

bool IsTerrainPath(std::string_view path) {
  return HasSourceExtension(path, ".tif") || HasSourceExtension(path, ".tiff");
}

bool SameTerrainOptions(const util::SiteTerrainSettings &lhs, const util::SiteTerrainSettings &rhs) {
  const auto &a = lhs.window;
  const auto &b = rhs.window;
  return lhs.role == rhs.role && lhs.metresPerElevationUnit == rhs.metresPerElevationUnit &&
      a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

bool ValidTerrainWindow(const util::SiteTerrainWindow &window) {
  return (window.x == 0u && window.y == 0u && window.width == 0u && window.height == 0u) ||
      (window.width > 0u && window.height > 0u);
}

void EditTerrainSettings(util::SiteTerrainSettings &settings) {
  ImGui::TextUnformatted("Terrain role");
  int role = static_cast<int>(settings.role);
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::Combo("##TerrainRole", &role, kTerrainRoleNames.data(), static_cast<int>(kTerrainRoleNames.size())))
    settings.role = static_cast<util::SiteTerrainRole>(role);

  ImGui::TextWrapped("Raster window in pixels. Leave all four fields at zero for a top-left preview of up to 256 × 256 samples.");
  const std::array labels{"First column", "First row", "Columns", "Rows"};
  const std::array fields{&settings.window.x, &settings.window.y, &settings.window.width, &settings.window.height};
  const bool columns = ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 20.0f &&
      ImGui::BeginTable("TerrainWindowInputs", 2, ImGuiTableFlags_SizingStretchSame);
  for (size_t i = 0; i < fields.size(); ++i) {
    if (columns) ImGui::TableNextColumn();
    ImGui::TextUnformatted(labels[i]);
    ImGui::PushID(labels[i]);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputScalar("##Pixels", ImGuiDataType_U32, fields[i]);
    ImGui::PopID();
  }
  if (columns) ImGui::EndTable();
  if (!ValidTerrainWindow(settings.window))
    ImGui::TextWrapped("Set both window dimensions or leave all fields at zero.");

  bool declared = settings.metresPerElevationUnit.has_value();
  if (ImGui::Checkbox("Declare elevation units", &declared)) {
    if (declared) settings.metresPerElevationUnit = 1.0;
    else settings.metresPerElevationUnit.reset();
  }
  ImGui::SetItemTooltip("Use this when the GeoTIFF does not declare elevation units.");
  if (settings.metresPerElevationUnit)
    SiteNumberInput("Metres per elevation unit", *settings.metresPerElevationUnit);
}

bool ValidTerrainSettings(const util::SiteTerrainSettings &settings) {
  return ValidTerrainWindow(settings.window) && (!settings.metresPerElevationUnit ||
      (*settings.metresPerElevationUnit > 0.0 && std::isfinite(*settings.metresPerElevationUnit)));
}

constexpr ImU32 kSectionTerrainColor = IM_COL32(119, 223, 164, 255);
constexpr ImU32 kSectionIfcColor = IM_COL32(117, 180, 239, 255);
constexpr ImU32 kSectionGapColor = IM_COL32(255, 190, 99, 255);
constexpr ImU32 kSectionMarkerColor = IM_COL32(253, 230, 149, 255);
constexpr ImU32 kSectionMarkerBackground = IM_COL32(11, 18, 27, 235);
constexpr ImU32 kSectionSurveyColor = IM_COL32(112, 235, 243, 255);
constexpr ImU32 kSectionObservedBin = IM_COL32(99, 192, 210, 255);
constexpr ImU32 kSectionUnobservedBin = IM_COL32(156, 128, 188, 255);
constexpr ImU32 kSectionDeviationWithin = IM_COL32(82, 205, 188, 255);
constexpr ImU32 kSectionDeviationExceeds = IM_COL32(255, 147, 87, 255);
constexpr ImU32 kSectionDeviationAmbiguous = IM_COL32(218, 158, 252, 255);
constexpr ImU32 kSectionBorehole = IM_COL32(234, 177, 101, 255);
constexpr ImU32 kSectionBoreholeGap = IM_COL32(164, 174, 189, 255);
constexpr ImU32 kSectionInterpretation = IM_COL32(201, 151, 228, 255);
constexpr size_t kSectionGeologyPaintLimit = 4096;

struct SectionLayerVisibility {
  bool terrain{}, ifc{}, survey{}, deviation{};
};

enum class GeologyTraceKind { Collar, Measured, Gap, Interpretation };

struct GeologyTrace {
  GeologyTraceKind kind{};
  size_t dataset{}, record{}, detail{};
  double fromStation{}, toStation{}, fromElevation{}, toElevation{};
};

std::vector<GeologyTrace> SectionGeologyTraces(const util::SiteSectionGeologyResult& result) {
  std::vector<GeologyTrace> traces;
  for (size_t datasetIndex = 0; datasetIndex < result.datasets.size(); ++datasetIndex) {
    const auto& dataset = result.datasets[datasetIndex];
    for (size_t index = 0; index < dataset.surfaces.size(); ++index) {
      const auto& segments = dataset.surfaces[index].segments;
      for (size_t segmentIndex = 0; segmentIndex < segments.size(); ++segmentIndex) {
        const auto& segment = segments[segmentIndex];
        traces.push_back({GeologyTraceKind::Interpretation, datasetIndex, index, segmentIndex,
                          segment.fromStationMetres, segment.toStationMetres,
                          segment.fromElevationMetres, segment.toElevationMetres});
      }
    }
    for (size_t index = 0; index < dataset.boreholes.size(); ++index) {
      const auto& borehole = dataset.boreholes[index];
      for (size_t intervalIndex = 0; intervalIndex < borehole.intervals.size(); ++intervalIndex) {
        const auto& interval = borehole.intervals[intervalIndex];
        traces.push_back({interval.intervalIndex ? GeologyTraceKind::Measured : GeologyTraceKind::Gap,
                          datasetIndex, index, intervalIndex, borehole.stationMetres, borehole.stationMetres,
                          interval.fromElevationMetres, interval.toElevationMetres});
      }
      traces.push_back({GeologyTraceKind::Collar, datasetIndex, index, 0, borehole.stationMetres,
                        borehole.stationMetres, borehole.collarElevationMetres, borehole.collarElevationMetres});
    }
  }
  return traces;
}

struct SectionGeologyPlot {
  const util::SiteSectionGeologyResult* result{};
  std::span<const GeologyTrace> traces;
  std::optional<size_t>& selected;
  bool boreholes{}, interpretations{};
  double startFraction{}, spanFraction{1.0};

  bool visible(const GeologyTrace& trace) const {
    return trace.kind == GeologyTraceKind::Interpretation ? interpretations : boreholes;
  }
};

void DrawGeologyProvenance(const util::SiteGeologyProvenance& source) {
  ImGui::TextWrapped("Source  %s", source.reference.c_str());
  if (source.scaleDenominator)
    ImGui::TextWrapped("Source scale  1:%.9g", *source.scaleDenominator);
  if (source.verticalUncertaintyMetres)
    ImGui::TextWrapped("Reported vertical uncertainty  %.9g m", *source.verticalUncertaintyMetres);
}

void DrawGeologyEvidence(const util::SiteSectionGeologyResult& result, const GeologyTrace& trace, bool includeFile) {
  const auto& dataset = result.datasets[trace.dataset];
  const auto& data = *dataset.input.source;
  if (trace.kind == GeologyTraceKind::Interpretation) {
    const auto& projected = dataset.surfaces[trace.record];
    const auto& surface = data.surfaces[projected.surfaceIndex];
    const auto& segment = projected.segments[trace.detail];
    ImGui::TextWrapped("Interpreted surface  %s (%s)", surface.name.c_str(), surface.id.c_str());
    ImGui::TextWrapped("Triangle %zu · Station %.9g to %.9g m", segment.triangleIndex + 1,
                       trace.fromStation, trace.toStation);
    ImGui::TextWrapped("Elevation %.9g to %.9g m", trace.fromElevation, trace.toElevation);
    DrawGeologyProvenance(surface.source);
  } else {
    const auto& projected = dataset.boreholes[trace.record];
    const auto& hole = data.boreholes[projected.boreholeIndex];
    ImGui::TextWrapped("Borehole  %s", hole.id.c_str());
    ImGui::TextWrapped("Station %.9g m · Signed offset %+.9g m", projected.stationMetres, projected.lateralOffsetMetres);
    ImGui::TextWrapped("Collar E %.12g m · N %.12g m · Elevation %.9g m",
        hole.collarMetres[0], hole.collarMetres[1], projected.collarElevationMetres);
    if (trace.kind != GeologyTraceKind::Collar) {
      const auto& interval = projected.intervals[trace.detail];
      if (interval.intervalIndex) {
        const auto& measured = hole.intervals[*interval.intervalIndex];
        ImGui::TextWrapped("Measured interval %zu · %s", measured.sourceRow, measured.lithology.c_str());
      } else {
        ImGui::TextUnformatted("No valid interval logged");
      }
      ImGui::TextWrapped("Depth %.9g to %.9g m · Elevation %.9g to %.9g m", interval.fromDepthMetres,
                         interval.toDepthMetres, interval.fromElevationMetres, interval.toElevationMetres);
    }
    DrawGeologyProvenance(hole.source);
  }
  if (includeFile) {
    ImGui::TextWrapped("Original height reference  %s", data.verticalReference.c_str());
    if (const auto& conversion = dataset.input.heightConversion)
      ImGui::TextWrapped("Height offset %+.9g m · %s", conversion->offsetMetres, conversion->method.c_str());
    ImGui::TextWrapped("File  %s", util::pathToUtf8(data.path).c_str());
    ImGui::TextWrapped("SHA-256  %s", data.fingerprint.digest.c_str());
  }
}

std::string GeologyTraceName(const util::SiteSectionGeologyResult& result, const GeologyTrace& trace) {
  const auto& dataset = result.datasets[trace.dataset];
  const auto& source = *dataset.input.source;
  if (trace.kind == GeologyTraceKind::Interpretation) {
    const auto& projected = dataset.surfaces[trace.record];
    const auto& surface = source.surfaces[projected.surfaceIndex];
    return std::format("{} · Triangle {}", surface.name, projected.segments[trace.detail].triangleIndex + 1);
  }
  const auto& projected = dataset.boreholes[trace.record];
  const auto& hole = source.boreholes[projected.boreholeIndex];
  if (trace.kind == GeologyTraceKind::Collar) return hole.id + " · Collar";
  const auto& interval = projected.intervals[trace.detail];
  const char* lithology = interval.intervalIndex ? hole.intervals[*interval.intervalIndex].lithology.c_str() : "Gap";
  return std::format("{} · {:.7g}–{:.7g} m · {}", hole.id, interval.fromDepthMetres, interval.toDepthMetres, lithology);
}

float SectionSegmentDistance(ImVec2 mouse, ImVec2 a, ImVec2 b, float& fraction) {
  const ImVec2 d{b.x - a.x, b.y - a.y};
  const float squaredLength = d.x * d.x + d.y * d.y;
  fraction = squaredLength > 0.0f
      ? std::clamp(((mouse.x - a.x) * d.x + (mouse.y - a.y) * d.y) / squaredLength, 0.0f, 1.0f) : 0.0f;
  const float dx = mouse.x - std::lerp(a.x, b.x, fraction);
  const float dy = mouse.y - std::lerp(a.y, b.y, fraction);
  return dx * dx + dy * dy;
}

struct SectionGeologyPaint {
  std::optional<size_t> hit;
  bool measured{}, gaps{}, interpreted{}, limited{};
};

SectionGeologyPaint DrawSectionGeologyTraces(const SectionGeologyPlot& geology, const auto& project, ImRect plot,
                                             double firstStation, double lastStation, ImDrawList& draw,
                                             float dpi, float font, bool hovered, ImVec2 mouse) {
  SectionGeologyPaint paint;
  if (!geology.result) return paint;
  const auto inStationView = [&](const auto& trace) {
    return geology.visible(trace) && std::max(trace.fromStation, trace.toStation) >= firstStation &&
        std::min(trace.fromStation, trace.toStation) <= lastStation;
  };
  const auto count = static_cast<size_t>(std::ranges::count_if(geology.traces, inStationView));
  const size_t stride = std::max(size_t{1}, (count + kSectionGeologyPaintLimit - 1) / kSectionGeologyPaintLimit);
  paint.limited = stride > 1;
  size_t visible{};
  float lastLabelX = -std::numeric_limits<float>::infinity();
  float nearest = 49.0f * dpi * dpi;
  for (size_t index = 0; index < geology.traces.size(); ++index) {
    const auto& trace = geology.traces[index];
    if (!inStationView(trace)) continue;
    const bool selected = geology.selected == index;
    if (visible++ % stride != 0 && !selected) continue;
    const auto a = project(trace.fromStation, trace.fromElevation);
    const auto b = project(trace.toStation, trace.toElevation);
    const auto top = std::min(a.y, b.y);
    const auto bottom = std::max(a.y, b.y);
    const float halfWidth = 4.5f * dpi;
    switch (trace.kind) {
    case GeologyTraceKind::Interpretation:
      paint.interpreted = true;
      if (selected) draw.AddLine(a, b, IM_COL32_WHITE, 4.0f * dpi);
      draw.AddLine(a, b, kSectionInterpretation, 2.0f * dpi);
      break;
    case GeologyTraceKind::Measured:
      paint.measured = true;
      draw.AddRectFilled({a.x - halfWidth, top}, {a.x + halfWidth, bottom}, kSectionBorehole);
      draw.AddRect({a.x - halfWidth, top}, {a.x + halfWidth, bottom},
                   selected ? IM_COL32_WHITE : kSectionMarkerBackground, 0.0f, dpi);
      break;
    case GeologyTraceKind::Gap:
      paint.gaps = true;
      draw.AddRect({a.x - halfWidth, top}, {a.x + halfWidth, bottom},
                   selected ? IM_COL32_WHITE : kSectionBoreholeGap, 0.0f, dpi);
      if (bottom - top > 5.0f * dpi) {
        for (int tick = 1; tick <= 3; ++tick) {
          const float y = std::lerp(top, bottom, float(tick) / 4.0f);
          draw.AddLine({a.x - 2.0f * dpi, y}, {a.x + 2.0f * dpi, y - dpi}, kSectionBoreholeGap, dpi);
        }
      }
      break;
    case GeologyTraceKind::Collar: {
      paint.measured = true;
      draw.AddTriangleFilled({a.x - halfWidth, a.y - 4.0f * dpi}, {a.x + halfWidth, a.y - 4.0f * dpi},
                             a, selected ? IM_COL32_WHITE : kSectionBorehole);
      const auto& dataset = geology.result->datasets[trace.dataset];
      const auto& id = dataset.input.source->boreholes[dataset.boreholes[trace.record].boreholeIndex].id;
      const auto labelWidth = ImGui::CalcTextSize(id.c_str()).x;
      const float x = std::min(a.x + 6.0f * dpi, plot.Max.x - labelWidth);
      if (x >= plot.Min.x && (selected || x > lastLabelX + 6.0f * dpi)) {
        const float y = std::max(a.y - font - 4.0f * dpi, plot.Min.y + 2.0f * dpi);
        draw.AddRectFilled({x - dpi, y}, {x + labelWidth + dpi, y + font}, kSectionMarkerBackground);
        draw.AddText({x, y}, kSectionBorehole, id.c_str());
        lastLabelX = x + labelWidth;
      }
      break;
    }
    }
    if (!hovered) continue;
    float fraction{};
    const float distance = SectionSegmentDistance(mouse, a, b, fraction);
    if (distance < nearest) {
      nearest = distance;
      paint.hit = index;
    }
  }
  return paint;
}

const util::SurveySectionObservation* FindSectionObservation(const util::SurveySectionResult& survey, uint32_t index) {
  const auto hit = std::ranges::lower_bound(survey.observations, index, {}, &util::SurveySectionObservation::sampleIndex);
  return hit != survey.observations.end() && hit->sampleIndex == index ? &*hit : nullptr;
}

const util::SurveyDeviationSample* SectionDeviation(const util::SurveySectionResult& survey, uint32_t index) {
  return survey.deviation && index < survey.deviation->samples.size() ? &survey.deviation->samples[index] : nullptr;
}

ImU32 SectionDeviationColor(const util::SurveyDeviationSample& evidence, double tolerance) {
  if (evidence.competingMatch) return kSectionDeviationAmbiguous;
  return evidence.match->distanceMetres <= tolerance ? kSectionDeviationWithin : kSectionDeviationExceeds;
}

void DrawSectionSurveyObservation(const util::SurveySectionResult& survey, const util::SurveySectionObservation& observation) {
  ImGui::SeparatorText("Survey observation");
  const auto filename = util::pathToUtf8(survey.cloud->path.filename());
  ImGui::TextWrapped("Survey  %s", filename.c_str());
  ImGui::SetItemTooltip("Survey SHA-256  %s\nRegistered IFC SHA-256  %s", survey.registration.surveyFingerprint.digest.c_str(),
      survey.registration.target.fingerprint.digest.c_str());
  ImGui::TextWrapped("Sample %u   |   Station %.9g m   |   Offset %+.9g m", observation.sampleIndex,
      observation.stationMetres, observation.lateralOffsetMetres);
  const auto& original = survey.cloud->samples.at(observation.sampleIndex).xyz;
  ImGui::TextWrapped("Original XYZ (source units)  %.15g, %.15g, %.15g", original[0], original[1], original[2]);
  const auto& point = observation.projectMetres;
  ImGui::TextWrapped("Measured project XYZ (m)  %.12g, %.12g, %.12g", point[0], point[1], point[2]);
  ImGui::TextWrapped("Projected section elevation  %.9g m", observation.elevationMetres);
  if (observation.terrainElevationMetres)
    ImGui::TextWrapped("Centreline terrain %s at station  %.9g m",
        survey.terrainResidualQualified ? "elevation" : "working height", *observation.terrainElevationMetres);
  if (observation.terrainResidualMetres) {
    ImGui::TextWrapped("Measured elevation minus terrain  %+.9g m", *observation.terrainResidualMetres);
  } else if (!survey.terrainResidualQualified) {
    ImGui::TextWrapped("Terrain residual unavailable. The survey and terrain need a verified common height reference.");
  } else {
    ImGui::TextWrapped("Terrain residual unavailable at this station.");
  }
  const auto* deviation = SectionDeviation(survey, observation.sampleIndex);
  if (!deviation) {
    ImGui::TextWrapped("Run the survey deviation analysis to inspect its IFC match here.");
  } else if (!deviation->match) {
    ImGui::TextWrapped("No IFC surface inside the deviation search radius.");
  } else {
    const auto showMatch = [&](const util::SurveySurfaceMatch& match, const char* label) {
      const auto& occurrence = survey.deviation->elements.at(match.occurrenceIndex).occurrence;
      ImGui::TextWrapped("%s  %s", label, occurrence.name.c_str());
      ImGui::TextWrapped("IFC occurrence  %s", occurrence.id.c_str());
      if (!occurrence.globalId.empty()) ImGui::TextWrapped("IFC GlobalId  %s", occurrence.globalId.c_str());
      ImGui::TextWrapped("IFC design XYZ (m)  %.12g, %.12g, %.12g", match.surfaceMetres[0],
          match.surfaceMetres[1], match.surfaceMetres[2]);
      ImGui::TextWrapped("Unsigned distance to this IFC surface  %.9g mm", match.distanceMetres * 1000.0);
    };
    if (deviation->competingMatch) ImGui::TextWrapped("Ambiguous IFC match");
    showMatch(*deviation->match, deviation->competingMatch ? "Closest IFC candidate" : "Matched IFC occurrence");
    if (deviation->competingMatch) showMatch(*deviation->competingMatch, "Competing IFC candidate");
  }
}

std::optional<double> TerrainSectionHeight(const IfcSiteSectionProfileUi &profile, double station) {
  const auto segment = std::ranges::lower_bound(profile.terrain, station, {},
      &IfcSiteSectionSegmentUi::toStationMetres);
  if (segment == profile.terrain.end() || station < segment->fromStationMetres ||
      segment->toStationMetres <= segment->fromStationMetres)
    return std::nullopt;
  return std::lerp(segment->fromElevationMetres, segment->toElevationMetres,
      (station - segment->fromStationMetres) / (segment->toStationMetres - segment->fromStationMetres));
}

void DrawSiteSectionProbe(const IfcSiteSectionProbeUi &probe) {
  ImGui::SeparatorText("Located point");
  ImGui::TextWrapped("Distance along section  %.9g m", probe.stationMetres);
  ImGui::TextWrapped("Site easting  %.12g m   Northing  %.12g m", probe.siteMetres[0], probe.siteMetres[1]);
  if (!probe.occurrenceLabel.empty()) {
    ImGui::TextWrapped("IFC  %s", probe.occurrenceLabel.c_str());
    ImGui::TextWrapped("IFC elevation  %.9g m", probe.siteMetres[2]);
  } else if (!probe.terrainElevationMetres) {
    ImGui::TextWrapped("Located elevation  %.9g m", probe.siteMetres[2]);
  }
  if (probe.terrainElevationMetres)
    ImGui::TextWrapped("Terrain elevation  %.9g m", *probe.terrainElevationMetres);
  else
    ImGui::TextWrapped("Terrain sample unavailable at this distance.");
  if (probe.clearanceMetres)
    ImGui::TextWrapped("IFC elevation minus terrain  %+.9g m", *probe.clearanceMetres);
  if (!probe.verticalDiagnostic.empty())
    ImGui::TextWrapped("%s", probe.verticalDiagnostic.c_str());
}

std::optional<IfcSiteSectionLocate> DrawSiteSectionProfile(const IfcSiteSectionProfileUi &profile,
    const std::optional<IfcSiteSectionProbeUi> &probe, double fallbackElevation, SectionLayerVisibility layers,
    const util::SurveySectionResult* survey, const util::SurveySectionObservation* selected,
    const SectionGeologyPlot& geology) {
  const float width = ImGui::GetContentRegionAvail().x;
  const float font = ImGui::GetFontSize();
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  if (width < 9.5f * font) {
    ImGui::TextWrapped("Widen this panel to inspect the section profile.");
    return std::nullopt;
  }
  if (!std::isfinite(profile.lengthMetres) || profile.lengthMetres <= 0.0) return std::nullopt;
  const double firstStation = profile.lengthMetres * geology.startFraction;
  const double stationSpan = profile.lengthMetres * geology.spanFraction;
  const double lastStation = firstStation + stationSpan;

  double low = std::numeric_limits<double>::infinity();
  double high = -std::numeric_limits<double>::infinity();
  const auto bound = [&](const std::vector<IfcSiteSectionSegmentUi> &segments) {
    for (const auto &segment : segments) {
      low = std::min({low, segment.fromElevationMetres, segment.toElevationMetres});
      high = std::max({high, segment.fromElevationMetres, segment.toElevationMetres});
    }
  };
  if (layers.terrain) bound(profile.terrain);
  if (layers.ifc) bound(profile.ifc);
  for (const auto& trace : geology.traces) {
    if (!geology.visible(trace)) continue;
    low = std::min({low, trace.fromElevation, trace.toElevation});
    high = std::max({high, trace.fromElevation, trace.toElevation});
  }
  const bool showObservations = survey && (layers.survey || layers.deviation);
  const auto plottedObservations = [&](const auto& visit) {
    if (!showObservations) return;
    if (layers.survey) {
      for (const auto index : survey->plotObservationIndices)
        visit(survey->observations[index], static_cast<const util::SurveyDeviationSample*>(nullptr));
    }
    if (layers.deviation) {
      for (const auto index : survey->plotDeviationObservationIndices) {
        const auto& observation = survey->observations[index];
        if (const auto* deviation = SectionDeviation(*survey, observation.sampleIndex); deviation && deviation->match)
          visit(observation, deviation);
      }
    }
  };
  const auto boundObservation = [&](const auto& observation) {
    low = std::min(low, observation.elevationMetres);
    high = std::max(high, observation.elevationMetres);
  };
  plottedObservations([&](const auto& observation, const auto*) { boundObservation(observation); });
  if (showObservations && selected) boundObservation(*selected);
  if (!std::isfinite(low) || !std::isfinite(high)) low = high = fallbackElevation;
  const double padding = std::max((high - low) * 0.06, 0.1);
  low -= padding;
  high += padding;
  const double heightRange = high - low;
  if (!std::isfinite(heightRange) || heightRange <= 0.0) {
    ImGui::TextWrapped("The elevation range cannot be plotted at this scale.");
    return std::nullopt;
  }

  const auto tickLabel = [](double value) {
    std::array<char, 32> text{};
    std::snprintf(text.data(), text.size(), "%.7g", value);
    return text;
  };
  constexpr int elevationIntervals = 4;
  std::array<std::array<char, 32>, elevationIntervals + 1> elevationTicks{};
  float widestTick{};
  for (int i = 0; i <= elevationIntervals; ++i) {
    auto &label = elevationTicks[static_cast<size_t>(i)];
    label = tickLabel(std::lerp(high, low, double(i) / elevationIntervals));
    widestTick = std::max(widestTick, ImGui::CalcTextSize(label.data()).x);
  }
  const auto lastStationLabel = tickLabel(lastStation);
  const float left = std::min(widestTick + font * 0.65f, width * 0.42f);
  const float right = std::min(ImGui::CalcTextSize(lastStationLabel.data()).x * 0.5f + font * 0.3f, width * 0.20f);
  const float plotHeight = std::clamp(width * 0.48f, font * 8.0f, font * 18.0f);
  const auto origin = ImGui::GetCursorScreenPos();
  const ImRect plot({origin.x + left, origin.y + font * 1.65f},
      {origin.x + width - right, origin.y + font * 1.65f + plotHeight});
  const float itemHeight = plotHeight + font * 4.35f;
  const bool clicked = ImGui::InvisibleButton("##SiteSectionPlot", {width, itemHeight});
  const auto mouse = ImGui::GetIO().MousePos;
  const bool hovered = ImGui::IsItemHovered() && plot.Contains(mouse);
  if (!ImGui::IsItemVisible()) return std::nullopt;

  auto *draw = ImGui::GetWindowDrawList();
  const ImU32 textColor = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  const ImU32 gridColor = ImGui::GetColorU32(ImGuiCol_TableBorderLight);
  const auto project = [&](double station, double elevation) {
    return ImVec2{plot.Min.x + float((station - firstStation) / stationSpan) * plot.GetWidth(),
                  plot.Max.y - float((elevation - low) / heightRange) * plotHeight};
  };
  draw->PushClipRect(origin, {origin.x + width, origin.y + itemHeight}, true);
  draw->AddRectFilled(plot.Min, plot.Max, ImGui::GetColorU32(ImGuiCol_ChildBg));
  const bool qualified = !profile.verticalReference.empty() &&
      (!layers.terrain || profile.terrain.empty() || profile.terrainHeightQualified) &&
      (!layers.ifc || profile.ifc.empty() || profile.ifcHeightsQualified) &&
      (!showObservations || survey->terrainResidualQualified);
  draw->AddText(origin, textColor, qualified ? "Elevation (m)" : "Working elevation (m)");
  for (int i = 0; i <= elevationIntervals; ++i) {
    const float y = std::lerp(plot.Min.y, plot.Max.y, float(i) / elevationIntervals);
    draw->AddLine({plot.Min.x, y}, {plot.Max.x, y}, gridColor);
  }
  draw->PushClipRect(origin, {plot.Min.x, plot.Max.y + font}, true);
  for (int i = 0; i <= elevationIntervals; ++i) {
    const float y = std::lerp(plot.Min.y, plot.Max.y, float(i) / elevationIntervals);
    const char *label = elevationTicks[static_cast<size_t>(i)].data();
    draw->AddText({std::max(origin.x, plot.Min.x - ImGui::CalcTextSize(label).x - font * 0.30f), y - font * 0.5f},
        textColor, label);
  }
  draw->PopClipRect();
  const float stationLabelWidth = std::max(ImGui::CalcTextSize(lastStationLabel.data()).x, font * 2.0f);
  const int stationIntervals = std::clamp(static_cast<int>(plot.GetWidth() / (stationLabelWidth + font * 0.7f)), 1, 5);
  for (int i = 0; i <= stationIntervals; ++i) {
    const double fraction = double(i) / stationIntervals;
    const float x = std::lerp(plot.Min.x, plot.Max.x, float(fraction));
    const auto label = tickLabel(firstStation + fraction * stationSpan);
    draw->AddLine({x, plot.Min.y}, {x, plot.Max.y}, gridColor);
    const float labelWidth = ImGui::CalcTextSize(label.data()).x;
    draw->AddText({std::clamp(x - labelWidth * 0.5f, origin.x, std::max(origin.x, origin.x + width - labelWidth)),
        plot.Max.y + font * 0.25f}, textColor, label.data());
  }
  constexpr const char *stationTitle = "Distance along section (m)";
  draw->AddText({origin.x + std::max(0.0f, (width - ImGui::CalcTextSize(stationTitle).x) * 0.5f),
      plot.Max.y + font * 1.5f}, textColor, stationTitle);

  draw->PushClipRect(plot.Min, {plot.Max.x + 1.0f, plot.Max.y + 1.0f}, true);
  bool hasGaps{};
  const auto drawGap = [&](double from, double to) {
    from = std::max(from, firstStation);
    to = std::min(to, lastStation);
    if (to - from <= profile.lengthMetres * 1e-12) return;
    hasGaps = true;
    const float x0 = project(from, low).x;
    const float x1 = std::min(plot.Max.x, std::max(x0 + dpi, project(to, low).x));
    draw->AddRectFilled({x0, plot.Min.y}, {x1, plot.Max.y}, IM_COL32(255, 190, 99, 24));
    draw->AddLine({x0, plot.Max.y - dpi}, {x1, plot.Max.y - dpi}, kSectionGapColor, 2.0f * dpi);
  };
  if (layers.terrain) {
    double previousEnd{};
    for (const auto &segment : profile.terrain) {
      drawGap(previousEnd, segment.fromStationMetres);
      previousEnd = std::max(previousEnd, segment.toStationMetres);
    }
    drawGap(previousEnd, profile.lengthMetres);
  }

  const auto drawSegments = [&](const std::vector<IfcSiteSectionSegmentUi> &segments, ImU32 color, float thickness) {
    for (const auto &segment : segments)
      draw->AddLine(project(segment.fromStationMetres, segment.fromElevationMetres),
          project(segment.toStationMetres, segment.toElevationMetres), color, thickness * dpi);
  };
  if (layers.ifc) drawSegments(profile.ifc, kSectionIfcColor, 1.5f);
  if (layers.terrain) drawSegments(profile.terrain, kSectionTerrainColor, 2.3f);

  const auto geologyPaint = DrawSectionGeologyTraces(geology, project, plot, firstStation, lastStation,
                                                    *draw, dpi, font, hovered, mouse);
  bool hasUnobservedBin{};
  if (showObservations && !survey->stationCounts.empty()) {
    const double step = profile.lengthMetres / static_cast<double>(survey->stationCounts.size());
    for (size_t i = 0; i < survey->stationCounts.size(); ++i) {
      const auto x0 = project(step * static_cast<double>(i), low).x;
      const auto x1 = project(step * static_cast<double>(i + 1), low).x;
      if (x1 < plot.Min.x || x0 > plot.Max.x) continue;
      const bool observed = survey->stationCounts[i] != 0;
      hasUnobservedBin |= !observed;
      draw->AddRectFilled({x0, plot.Min.y}, {x1, plot.Min.y + 4.0f * dpi},
          observed ? kSectionObservedBin : kSectionUnobservedBin);
    }
  }
  const auto drawObservation = [&](const util::SurveySectionObservation& observation,
                                   const util::SurveyDeviationSample* deviation) {
    const auto position = project(observation.stationMetres, observation.elevationMetres);
    if (deviation) {
      draw->AddCircle(position, 4.0f * dpi, SectionDeviationColor(*deviation, survey->deviation->settings.toleranceMetres),
          10, 1.35f * dpi);
    } else {
      draw->AddCircleFilled(position, 2.2f * dpi, kSectionSurveyColor);
    }
  };
  plottedObservations(drawObservation);
  if (showObservations && selected) {
    const auto position = project(selected->stationMetres, selected->elevationMetres);
    draw->AddCircle(position, 5.7f * dpi, kSectionMarkerBackground, 12, 3.0f * dpi);
    draw->AddCircle(position, 5.7f * dpi, kSectionSurveyColor, 12, 1.4f * dpi);
  }

  if (probe) {
    const auto marker = project(probe->stationMetres, probe->siteMetres[2]);
    draw->AddLine({marker.x, plot.Min.y}, {marker.x, plot.Max.y}, kSectionMarkerColor, dpi);
    draw->AddCircleFilled(marker, 4.25f * dpi, kSectionMarkerBackground);
    draw->AddCircleFilled(marker, 2.8f * dpi, kSectionMarkerColor);
  }

  std::optional<IfcSiteSectionLocate> locate;
  if (geologyPaint.hit) {
    if (clicked) geology.selected = geologyPaint.hit;
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (ImGui::BeginTooltip()) {
      ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + font * 34.0f);
      DrawGeologyEvidence(*geology.result, geology.traces[*geologyPaint.hit], false);
      ImGui::PopTextWrapPos();
      ImGui::EndTooltip();
    }
  } else if (hovered) {
    locate.emplace();
    locate->revision = profile.revision;
    locate->snapToTerrain = layers.terrain;
    locate->stationMetres = firstStation + stationSpan * double(mouse.x - plot.Min.x) / plot.GetWidth();
    locate->elevationMetres = std::lerp(high, low, double(mouse.y - plot.Min.y) / plotHeight);
    const auto terrain = layers.terrain ? TerrainSectionHeight(profile, locate->stationMetres) : std::nullopt;
    if (terrain) locate->elevationMetres = *terrain;
    float nearest = 49.0f * dpi * dpi;
    for (size_t index = 0; layers.ifc && index < profile.ifc.size(); ++index) {
      const auto &segment = profile.ifc[index];
      const auto a = project(segment.fromStationMetres, segment.fromElevationMetres);
      const auto b = project(segment.toStationMetres, segment.toElevationMetres);
      float t{};
      const float distance = SectionSegmentDistance(mouse, a, b, t);
      if (distance >= nearest) continue;
      nearest = distance;
      locate->ifcSegment = index;
      locate->stationMetres = std::lerp(segment.fromStationMetres, segment.toStationMetres, double(t));
      locate->elevationMetres = std::lerp(segment.fromElevationMetres, segment.toElevationMetres, double(t));
    }
    const util::SurveySectionObservation* hoveredSurvey{};
    nearest = 49.0f * dpi * dpi;
    const auto hitObservation = [&](const auto& observation, const auto*) {
      const auto position = project(observation.stationMetres, observation.elevationMetres);
      const float dx = position.x - mouse.x, dy = position.y - mouse.y;
      const float distance = dx * dx + dy * dy;
      if (distance >= nearest) return;
      nearest = distance;
      hoveredSurvey = &observation;
    };
    plottedObservations(hitObservation);
    if (showObservations && selected) hitObservation(*selected, static_cast<const util::SurveyDeviationSample*>(nullptr));
    if (hoveredSurvey) {
      locate->stationMetres = hoveredSurvey->stationMetres;
      locate->elevationMetres = hoveredSurvey->elevationMetres;
      locate->ifcSegment.reset();
      locate->surveySampleIndex = hoveredSurvey->sampleIndex;
    }
    const auto marker = project(locate->stationMetres, locate->elevationMetres);
    draw->AddLine({marker.x, plot.Min.y}, {marker.x, plot.Max.y}, textColor, dpi);
    draw->AddCircleFilled(marker, 3.5f * dpi,
        hoveredSurvey ? kSectionSurveyColor : locate->ifcSegment ? kSectionIfcColor : textColor);
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (ImGui::BeginTooltip()) {
      ImGui::Text("Distance  %.9g m", locate->stationMetres);
      if (hoveredSurvey) {
        ImGui::Text("Survey sample %u   |   Elevation %.9g m", hoveredSurvey->sampleIndex, hoveredSurvey->elevationMetres);
        ImGui::Text("Signed lateral offset  %+.9g m", hoveredSurvey->lateralOffsetMetres);
      } else if (locate->ifcSegment) {
        ImGui::TextUnformatted(profile.ifc[*locate->ifcSegment].occurrenceLabel.c_str());
        ImGui::Text("IFC elevation  %.9g m", locate->elevationMetres);
      } else if (terrain) {
        ImGui::Text("Terrain elevation  %.9g m", *terrain);
      } else if (layers.terrain) {
        ImGui::TextUnformatted("Terrain gap");
      }
      ImGui::EndTooltip();
    }
  }
  draw->PopClipRect();
  draw->PopClipRect();

  const auto legend = [&](const char *label, ImU32 color) {
    if (ImGui::GetItemRectMin().y >= origin.y + itemHeight &&
        ImGui::GetItemRectMax().x + ImGui::CalcTextSize(label).x + ImGui::GetStyle().ItemSpacing.x <= origin.x + width)
      ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
  };
  if (layers.terrain) legend("Terrain", kSectionTerrainColor);
  if (layers.ifc) legend("IFC intersections", kSectionIfcColor);
  if (hasGaps) legend("Terrain gap", kSectionGapColor);
  if (geologyPaint.measured) legend("Measured logs", kSectionBorehole);
  if (geologyPaint.gaps) legend("Unlogged interval", kSectionBoreholeGap);
  if (geologyPaint.interpreted) legend("Interpreted surface", kSectionInterpretation);
  if (geologyPaint.limited)
    ImGui::TextWrapped("Dense geology is sampled for display. Inspect any trace in Geology evidence.");
  if (showObservations) {
    if (layers.survey) legend("Measured points", kSectionSurveyColor);
    if (layers.deviation && survey->deviation) {
      legend("Within IFC tolerance", kSectionDeviationWithin);
      legend("Above IFC tolerance", kSectionDeviationExceeds);
      legend("Ambiguous IFC match", kSectionDeviationAmbiguous);
    }
    if (hasUnobservedBin) legend("No survey observations in bin", kSectionUnobservedBin);
    if (!survey->stationCounts.empty())
      ImGui::TextWrapped("Survey strip uses %.3g m station bins.", profile.lengthMetres / double(survey->stationCounts.size()));
    if (layers.deviation && survey->deviation)
      ImGui::TextWrapped("IFC distance tolerance  %.9g mm", survey->deviation->settings.toleranceMetres * 1000.0);
  }
  ImGui::TextWrapped("Vertical exaggeration  %.3g×",
      (double(plotHeight) / heightRange) / (double(plot.GetWidth()) / stationSpan));
  return clicked ? locate : std::nullopt;
}

constexpr ImU32 kEarthworksCut = IM_COL32(238, 142, 91, 255);
constexpr ImU32 kEarthworksFill = IM_COL32(68, 187, 211, 255);
constexpr ImU32 kEarthworksLevel = IM_COL32(48, 65, 80, 255);
constexpr ImU32 kEarthworksUnknown = IM_COL32(113, 119, 127, 255);
constexpr ImU32 kEarthworksBackground = IM_COL32(22, 28, 36, 255);
constexpr ImU32 kEarthworksBoundary = IM_COL32(212, 220, 231, 255);

std::array<double, 4> EarthworksBoundaryBounds(const std::vector<std::array<double, 2>>& vertices) {
  auto bounds = std::array{vertices.front()[0], vertices.front()[1], vertices.front()[0], vertices.front()[1]};
  for (const auto& vertex : vertices) {
    bounds[0] = std::min(bounds[0], vertex[0]);
    bounds[1] = std::min(bounds[1], vertex[1]);
    bounds[2] = std::max(bounds[2], vertex[0]);
    bounds[3] = std::max(bounds[3], vertex[1]);
  }
  return bounds;
}

std::optional<std::array<double, 4>> EarthworksOverlap(const IfcEarthworksTerrainUi* existing,
    const IfcEarthworksTerrainUi* proposed) {
  if (!existing || !proposed || !existing->eastNorthBoundsMetres || !proposed->eastNorthBoundsMetres)
    return std::nullopt;
  const auto& a = *existing->eastNorthBoundsMetres;
  const auto& b = *proposed->eastNorthBoundsMetres;
  const auto bounds = std::array{std::max(a[0], b[0]), std::max(a[1], b[1]), std::min(a[2], b[2]), std::min(a[3], b[3])};
  return bounds[2] > bounds[0] && bounds[3] > bounds[1] ? std::optional{bounds} : std::nullopt;
}

ImVec4 EarthworksDifferenceColor(double difference, double range) {
  const float strength = range > 0.0 ? static_cast<float>(std::min(1.0, std::abs(difference) / range)) : 0.0f;
  const auto neutral = ImGui::ColorConvertU32ToFloat4(kEarthworksLevel);
  const auto end = ImGui::ColorConvertU32ToFloat4(difference < 0.0 ? kEarthworksCut : kEarthworksFill);
  return ImLerp(neutral, end, strength);
}

void DrawEarthworksScale(double range, bool hasCoverage) {
  ImGui::TextWrapped("Mean elevation change (m) · Proposed minus existing");
  const float width = ImGui::GetContentRegionAvail().x;
  if (width <= 0.0f) return;
  const float height = ImGui::GetFontSize() * 0.58f;
  const auto start = ImGui::GetCursorScreenPos();
  auto* draw = ImGui::GetWindowDrawList();
  const float halfway = start.x + width * 0.5f;
  const ImU32 low = range > 0.0 ? kEarthworksCut : kEarthworksLevel;
  const ImU32 high = range > 0.0 ? kEarthworksFill : kEarthworksLevel;
  draw->AddRectFilledMultiColor(start, {halfway, start.y + height}, low, kEarthworksLevel, kEarthworksLevel, low);
  draw->AddRectFilledMultiColor({halfway, start.y}, {start.x + width, start.y + height},
      kEarthworksLevel, high, high, kEarthworksLevel);
  ImGui::Dummy({width, height});
  if (range > 0.0)
    ImGui::TextWrapped("Cut  −%.5g m     ·     0 m     ·     Fill  +%.5g m", range, range);
  else if (hasCoverage)
    ImGui::TextUnformatted("0 m at covered cells");
  else
    ImGui::TextUnformatted("No shared ground elevations");
  const auto swatch = ImGui::GetCursorScreenPos();
  draw->AddRectFilled(swatch, {swatch.x + height, swatch.y + height}, kEarthworksUnknown);
  ImGui::Dummy({height, height});
  ImGui::SameLine();
  ImGui::TextWrapped("Unknown from missing data");
}

void DrawEarthworksCell(const geometry::TerrainEarthworksResult& result, size_t index) {
  const auto& cell = result.cells[index];
  const size_t column = index % result.width;
  const size_t row = index / result.width;
  const double east = result.originMetres[0] + (column + 0.5) * result.settings.cellSizeMetres;
  const double north = result.originMetres[1] + (row + 0.5) * result.settings.cellSizeMetres;
  ImGui::TextWrapped("Cell %zu E, %zu N · Centre E %.12g, N %.12g m", column + 1, row + 1, east, north);
  if (cell.coveredAreaSquareMetres > 0.0)
    ImGui::TextWrapped("Mean %+.7g m · Cut %.7g m³ · Fill %.7g m³", cell.meanDifferenceMetres, cell.cutCubicMetres,
        cell.fillCubicMetres);
  else
    ImGui::TextUnformatted("No shared ground elevations");
  ImGui::TextWrapped("Covered %.7g m² · Unknown %.7g m²", cell.coveredAreaSquareMetres, cell.unknownAreaSquareMetres);
}

void DrawEarthworksMap(const geometry::TerrainEarthworksResult& result, std::optional<size_t>& selectedCell) {
  const float width = ImGui::GetContentRegionAvail().x;
  if (width <= 0.0f || result.width == 0 || result.height == 0 ||
      result.cells.size() != size_t(result.width) * result.height)
    return;

  const float maxHeight = ImGui::GetFontSize() * 12.0f;
  const float pixelsPerCell = std::min(width / static_cast<float>(result.width), maxHeight / static_cast<float>(result.height));
  const ImVec2 plotSize{pixelsPerCell * result.width, pixelsPerCell * result.height};
  const float height = std::max(plotSize.y, ImGui::GetFontSize() * 3.0f);
  const bool clicked = ImGui::InvisibleButton("##EarthworksMap", {width, height});
  const ImRect canvas(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
  const ImVec2 plotStart{canvas.Min.x + (width - plotSize.x) * 0.5f, canvas.Min.y + (height - plotSize.y) * 0.5f};
  const ImRect plot(plotStart, {plotStart.x + plotSize.x, plotStart.y + plotSize.y});
  const auto toPixel = [&](double column, double row) {
    return ImVec2{plot.Min.x + static_cast<float>(column * pixelsPerCell),
        plot.Max.y - static_cast<float>(row * pixelsPerCell)};
  };

  double range{};
  for (const auto& cell : result.cells)
    range = std::max(range, std::abs(cell.meanDifferenceMetres));

  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(canvas.Min, canvas.Max, kEarthworksBackground);
  draw->PushClipRect(canvas.Min, canvas.Max, true);
  // Combine sub-pixel or dense cells for display. Inspection and quantities keep the original grid.
  const auto blockSize = [](uint32_t count, float span) {
    return static_cast<uint32_t>(std::ceil(count / std::clamp(span, 1.0f, 80.0f)));
  };
  const uint32_t strideX = blockSize(result.width, plotSize.x);
  const uint32_t strideY = blockSize(result.height, plotSize.y);
  const auto unknownColor = ImGui::ColorConvertU32ToFloat4(kEarthworksUnknown);
  for (uint32_t row = 0; row < result.height; row += strideY) {
    const uint32_t top = std::min(row + strideY, result.height);
    for (uint32_t column = 0; column < result.width; column += strideX) {
      const uint32_t right = std::min(column + strideX, result.width);
      double covered{}, unknown{}, signedIntegral{};
      for (uint32_t y = row; y < top; ++y) {
        for (uint32_t x = column; x < right; ++x) {
          const auto& cell = result.cells[size_t(y) * result.width + x];
          covered += cell.coveredAreaSquareMetres;
          unknown += cell.unknownAreaSquareMetres;
          signedIntegral += cell.meanDifferenceMetres * cell.coveredAreaSquareMetres;
        }
      }
      if (covered + unknown <= 0.0) continue;
      const auto tint = covered > 0.0
          ? ImLerp(EarthworksDifferenceColor(signedIntegral / covered, range), unknownColor,
                static_cast<float>(unknown / (covered + unknown)))
          : unknownColor;
      draw->AddRectFilled(toPixel(column, top), toPixel(right, row), ImGui::ColorConvertFloat4ToU32(tint));
    }
  }
  std::vector<ImVec2> outline;
  outline.reserve(result.settings.boundaryMetres.size());
  for (const auto& vertex : result.settings.boundaryMetres) {
    outline.push_back(toPixel((vertex[0] - result.originMetres[0]) / result.settings.cellSizeMetres,
        (vertex[1] - result.originMetres[1]) / result.settings.cellSizeMetres));
  }
  if (!outline.empty())
    draw->AddPolyline(outline.data(), static_cast<int>(outline.size()), kEarthworksBoundary, 1.0f, ImDrawFlags_Closed);

  const auto mouse = ImGui::GetMousePos();
  if (ImGui::IsItemHovered() && plot.Contains(mouse)) {
    const auto column = std::min(static_cast<uint32_t>((mouse.x - plot.Min.x) / pixelsPerCell), result.width - 1);
    const auto row = std::min(static_cast<uint32_t>((plot.Max.y - mouse.y) / pixelsPerCell), result.height - 1);
    const size_t index = size_t(row) * result.width + column;
    if (result.cells[index].boundaryAreaSquareMetres > 0.0) {
      draw->AddRect(toPixel(column, row + 1), toPixel(column + 1, row), IM_COL32_WHITE);
      if (clicked) selectedCell = index;
      if (ImGui::BeginTooltip()) {
        DrawEarthworksCell(result, index);
        ImGui::EndTooltip();
      }
    }
  }
  if (selectedCell && *selectedCell < result.cells.size()) {
    const size_t column = *selectedCell % result.width;
    const size_t row = *selectedCell / result.width;
    draw->AddRect(toPixel(column, row + 1), toPixel(column + 1, row), IM_COL32_WHITE, 0.0f, 2.0f);
  }
  draw->PopClipRect();
  ImGui::TextWrapped("North up · %u × %u cells · %.7g m spacing", result.width, result.height, result.settings.cellSizeMetres);
  DrawEarthworksScale(range, result.totals.coveredAreaSquareMetres > 0.0);
  if (selectedCell && *selectedCell < result.cells.size()) DrawEarthworksCell(result, *selectedCell);
}

} // namespace

struct GuiManager::IfcEarthworksPanelState {
  IfcEarthworksRequest draft;
  std::string exportPath, exportError;
  std::optional<size_t> selectedCell;
};

struct GuiManager::IfcSectionGeologyPanelState {
  std::shared_ptr<const util::SiteSectionGeologyResult> result;
  std::vector<GeologyTrace> traces;
  std::optional<size_t> selected;
  bool showBoreholes{true}, showInterpretations{true};
  float zoom{1.0f}, pan{50.0f};
  std::optional<double> appliedHalfWidth;
  double halfWidth{util::kDefaultGeologySectionHalfWidthMetres};
  std::string path, name, pickerError;
  std::optional<util::SiteVerticalConversion> heightConversion;
};

void GuiManager::openIfcSources() {
  ifcSourcesVisible_ = true;
  ifcSourcesFocus_ = true;
}

void GuiManager::selectIfcSource(const IfcSourcesUiRow &source) {
  if (selectedIfcSourceKey_ != source.key) {
    ifcRelinkPath_.clear();
    ifcRelinkPickerError_.clear();
  }
  selectedIfcSourceKey_ = source.key;
  ifcSourceName_ = source.name;
  const glm::dmat4 placement = source.projectFromSourceMetres.value_or(glm::dmat4(1.0));
  const auto angles = glm::degrees(glm::eulerAngles(glm::quat_cast(glm::dmat3(placement))));
  ifcTranslationMetres_ = {placement[3].x, placement[3].y, placement[3].z};
  ifcRotationDegrees_ = {angles.x, angles.y, angles.z};
  ifcRotationEdited_ = false;
  ifcDeclareUnits_ = source.unitManual || !source.metresPerSourceUnit;
  ifcMetresPerSourceUnit_ = source.metresPerSourceUnit.value_or(0.0);
}

void GuiManager::setIfcSourcesUiState(IfcSourcesUiState state) {
  const auto previous = std::ranges::find(ifcSourcesUiState_.rows, selectedIfcSourceKey_, &IfcSourcesUiRow::key);
  const auto current = std::ranges::find(state.rows, selectedIfcSourceKey_, &IfcSourcesUiRow::key);
  if (state.workspacePath != ifcSourcesUiState_.workspacePath && !state.workspacePath.empty())
    ifcWorkspacePath_ = state.workspacePath;
  if (state.rows.empty()) {
    selectedIfcSourceKey_.clear();
    ifcRelinkPath_.clear();
    ifcRelinkPickerError_.clear();
  } else if (current == state.rows.end()) {
    selectIfcSource(state.rows.front());
  } else if (previous == ifcSourcesUiState_.rows.end() || state.documentGeneration != ifcSourcesUiState_.documentGeneration ||
             current->name != previous->name || current->projectFromSourceMetres != previous->projectFromSourceMetres ||
             current->metresPerSourceUnit != previous->metresPerSourceUnit || current->unitManual != previous->unitManual) {
    selectIfcSource(*current);
  }
  if (previous != ifcSourcesUiState_.rows.end() && current != state.rows.end() && current->path != previous->path) {
    ifcRelinkPath_.clear();
    ifcRelinkPickerError_.clear();
  }
  const bool sourceWorkspaceChanged = state.rows.empty() != ifcSourcesUiState_.rows.empty() ||
      (!state.rows.empty() && state.rows.front().key != ifcSourcesUiState_.rows.front().key);
  const auto &oldSite = ifcSourcesUiState_.site;
  const bool siteWorkspaceChanged = sourceWorkspaceChanged || bool(state.site) != bool(oldSite) ||
      (!state.workspacePath.empty() && !ifcSourcesUiState_.workspacePath.empty() &&
       state.workspacePath != ifcSourcesUiState_.workspacePath);
  const bool frameChanged = state.site && oldSite && state.site->frame != oldSite->frame;
  if (siteWorkspaceChanged || frameChanged || state.documentGeneration != ifcSiteFramePendingGeneration_)
    ifcSiteFramePending_.reset();
  if (siteWorkspaceChanged || frameChanged) {
    ifcEarthworksPanel_.reset();
    ifcSectionGeologyPanel_.reset();
    ifcNeuralExclusionDrafts_.clear();
  } else if (ifcEarthworksPanel_ && state.earthworksRevision != ifcSourcesUiState_.earthworksRevision) {
    ifcEarthworksPanel_->selectedCell.reset();
  }
  if (state.site && oldSite && state.site != oldSite) {
    std::erase_if(ifcNeuralExclusionDrafts_, [&](const auto& draft) {
      const auto layer = std::ranges::find(state.site->layers, draft.first, &util::SiteLayer::key);
      const auto old = std::ranges::find(oldSite->layers, draft.first, &util::SiteLayer::key);
      return layer == state.site->layers.end() || old == oldSite->layers.end() ||
          !layer->neuralCapture || !old->neuralCapture || layer->fingerprint != old->fingerprint ||
          layer->neuralCapture->exclusionRegions != old->neuralCapture->exclusionRegions;
    });
  }
  if (siteWorkspaceChanged || frameChanged) {
    ifcSiteFrameDraft_ = state.site ? state.site->frame : util::SiteFrame{};
  }
  if (siteWorkspaceChanged || !state.site || (oldSite &&
      util::NormalizeSiteReference(state.site->frame.verticalReference) !=
          util::NormalizeSiteReference(oldSite->frame.verticalReference))) {
    ifcSiteHeightConversionDrafts_.clear();
  } else if (oldSite && state.site != oldSite) {
    std::erase_if(ifcSiteHeightConversionDrafts_, [&](const auto& entry) {
      const auto layer = std::ranges::find(state.site->layers, entry.first, &util::SiteLayer::key);
      const auto old = std::ranges::find(oldSite->layers, entry.first, &util::SiteLayer::key);
      return layer == state.site->layers.end() || old == oldSite->layers.end() ||
          layer->heightConversion != entry.second.applied || layer->fingerprint != old->fingerprint ||
          layer->path != old->path || util::NormalizeSiteReference(layer->verticalReference) !=
              util::NormalizeSiteReference(old->verticalReference);
    });
  }
  if (!state.site) {
    ifcSiteSectionDraft_ = {};
    ifcSiteSectionDraftApplied_.reset();
  } else if (siteWorkspaceChanged || frameChanged || ifcSiteSectionDraftApplied_ != state.site->section) {
    const auto &frame = state.site->frame;
    const auto next = state.site->section.value_or(util::SiteSection{
        .startEastNorthMetres = {frame.originMetres[0], frame.originMetres[1]},
        .endEastNorthMetres = {frame.originMetres[0], frame.originMetres[1]}});
    auto previous = ifcSiteSectionDraftApplied_.value_or(util::SiteSection{});
    previous.geologyHalfWidthMetres = next.geologyHalfWidthMetres;
    if (!siteWorkspaceChanged && !frameChanged && ifcSiteSectionDraftApplied_ && state.site->section && previous == next)
      ifcSiteSectionDraft_.geologyHalfWidthMetres = next.geologyHalfWidthMetres;
    else
      ifcSiteSectionDraft_ = next;
    ifcSiteSectionDraftApplied_ = state.site->section;
  }
  if (siteWorkspaceChanged) {
    ifcSiteLayerDraft_ = {};
    ifcSiteLayerPath_.clear();
    ifcSiteCheckDraft_ = {};
    ifcSiteCheckLayerKey_.clear();
    ifcSiteCheckUsePick_ = false;
    ifcTerrainLayerDrafts_.clear();
    ifcRadiancePlacementDrafts_.clear();
    ifcTerrainPickerError_.clear();
    ifcSiteSectionShowTerrain_ = ifcSiteSectionShowIfc_ = true;
    ifcSiteSectionShowSurvey_ = ifcSiteSectionShowDeviation_ = true;
    ifcSiteSectionExportPath_.clear();
    ifcSiteSectionExportError_.clear();
  } else if (state.site) {
    std::erase_if(ifcTerrainLayerDrafts_, [&](const IfcTerrainLayerDraft &draft) {
      return std::ranges::find(state.site->layers, draft.key, &util::SiteLayer::key) == state.site->layers.end();
    });
    if (state.site != oldSite)
      std::erase_if(ifcRadiancePlacementDrafts_, [&](const auto& draft) {
        const auto layer = std::ranges::find(state.site->layers, draft.first, &util::SiteLayer::key);
        const auto old = std::ranges::find(oldSite->layers, draft.first, &util::SiteLayer::key);
        return layer == state.site->layers.end() || old == oldSite->layers.end() ||
            !layer->neuralCapture || !old->neuralCapture ||
            layer->neuralCapture->placement != old->neuralCapture->placement;
      });
  }
  if (state.site && (siteWorkspaceChanged || frameChanged) && ifcSiteLayerDraft_.horizontalReference.empty())
    ifcSiteLayerDraft_.horizontalReference = state.site->frame.horizontalReference;
  if (siteWorkspaceChanged || state.siteSectionSurvey != ifcSourcesUiState_.siteSectionSurvey) {
    const auto& previousSurvey = ifcSourcesUiState_.siteSectionSurvey;
    const auto& nextSurvey = state.siteSectionSurvey;
    const bool replacedSurvey = siteWorkspaceChanged || !previousSurvey || !nextSurvey || previousSurvey->cloud != nextSurvey->cloud;
    if (replacedSurvey || (ifcSiteSectionSelectedSample_ && !FindSectionObservation(*nextSurvey, *ifcSiteSectionSelectedSample_))) {
      ifcSiteSectionSelectedSample_.reset();
      ifcSiteSectionSurveySample_ = 0;
    }
  }
  ifcSourcesUiState_ = std::move(state);
}

std::optional<IfcSourcesRequest> GuiManager::consumeIfcSourcesRequest() {
  return std::exchange(ifcSourcesRequest_, std::nullopt);
}

void GuiManager::queueIfcSourcesRequest(IfcSourcesRequest request) {
  request.documentGeneration = ifcSourcesUiState_.documentGeneration;
  ifcSourcesRequest_ = std::move(request);
}

void GuiManager::drawIfcSources(const GuiPanelBounds &workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !ifcSourcesVisible_) return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGuiID dockId{};
  if (const auto *sceneControls = ImGui::FindWindowByName("Scene Controls"))
    dockId = sceneControls->DockId;
  else if (const auto *settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls")))
    dockId = settings->DockId;
  if (dockId) {
    ImGui::SetNextWindowDockID(dockId, ImGuiCond_FirstUseEver);
  } else {
    const auto panel = constrainGuiPanelToWorkArea(workArea.position, workArea.size,
        {workArea.position + glm::vec2(16.0f * dpi), glm::vec2(460.0f, 680.0f) * dpi});
    ImGui::SetNextWindowPos({panel.position.x, panel.position.y}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({panel.size.x, panel.size.y}, ImGuiCond_FirstUseEver);
  }
  if (std::exchange(ifcSourcesFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kIfcSourcesWindow, &ifcSourcesVisible_)) {
    ImGui::End();
    return;
  }

  const auto &state = ifcSourcesUiState_;
  const float width = ImGui::GetContentRegionAvail().x;
  const float right = ImGui::GetCursorScreenPos().x + width;
  const auto &style = ImGui::GetStyle();
  const auto sameLineIfFits = [&](const char *label) {
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x +
        2.0f * style.FramePadding.x <= right)
      ImGui::SameLine();
  };

  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  ImGui::SetNextItemWidth(-1.0f);
  const bool addByPath = ImGui::InputTextWithHint("##IfcSourcePath", "IFC file path", &ifcAddPath_, ImGuiInputTextFlags_EnterReturnsTrue);
  if (ImGui::IsItemEdited()) ifcSourcesPickerError_.clear();
  if (ImGui::Button("Browse IFC...")) {
    if (auto path = BrowseIfcSource(ifcSourcesPickerError_)) {
      ifcAddPath_ = std::move(*path);
      queueIfcSourcesRequest({.command = IfcSourcesCommand::Add, .path = ifcAddPath_, .visible = true});
    }
  }
  sameLineIfFits("Add IFC");
  ImGui::BeginDisabled(ifcAddPath_.empty());
  const bool addClicked = ImGui::Button("Add IFC");
  ImGui::EndDisabled();
  if ((addClicked || addByPath) && !ifcAddPath_.empty()) {
    if (HasSourceExtension(ifcAddPath_, ".ifc")) {
      queueIfcSourcesRequest({.command = IfcSourcesCommand::Add, .path = ifcAddPath_, .visible = true});
      ifcSourcesPickerError_.clear();
    } else {
      ifcSourcesPickerError_ = "Choose an IFC (.ifc) file.";
    }
  }
  ImGui::EndDisabled();
  if (!ifcSourcesPickerError_.empty()) ImGui::TextWrapped("%s", ifcSourcesPickerError_.c_str());
  if (!state.diagnostic.empty()) {
    if (state.diagnosticIsError) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.49f, 1.0f));
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.diagnosticIsError) ImGui::PopStyleColor();
  }
  if (state.busy && ImGui::Button("Cancel")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Cancel});

  if (state.rows.empty()) {
    ImGui::TextWrapped(state.site ? "Add an IFC source to this site workspace." : "Add an IFC source or open a federation workspace.");
  } else {
    const bool showStatus = width >= ImGui::GetFontSize() * 21.0f;
    const auto rowCount = std::min(state.rows.size() + 1, size_t{7});
    const float tableHeight = static_cast<float>(rowCount) * (ImGui::GetFrameHeight() + 2.0f * style.CellPadding.y);
    constexpr auto tableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
        ImGuiTableFlags_NoSavedSettings;
    if (ImGui::BeginTable("##IfcSourceRows", showStatus ? 3 : 2, tableFlags, {0.0f, tableHeight})) {
      ImGui::TableSetupColumn("Show", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
      if (showStatus) ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 8.0f);
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(state.rows.size()));
      while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
          const auto &source = state.rows[static_cast<size_t>(index)];
          const auto &label = source.name.empty() ? source.key : source.name;
          ImGui::PushID(source.key.c_str());
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          bool visible = source.visible;
          ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
          if (ImGui::Checkbox("##IfcSourceVisible", &visible))
            queueIfcSourcesRequest({.command = IfcSourcesCommand::SetVisibility, .sourceKey = source.key, .visible = visible});
          ImGui::EndDisabled();
          ImGui::SetItemTooltip("Show %s", label.c_str());
          ImGui::TableNextColumn();
          ImGui::AlignTextToFramePadding();
          const auto position = ImGui::GetCursorScreenPos();
          const float nameWidth = ImGui::GetContentRegionAvail().x;
          if (ImGui::Selectable("##IfcSourceRow", selectedIfcSourceKey_ == source.key) && selectedIfcSourceKey_ != source.key)
            selectIfcSource(source);
          ImGui::SetItemTooltip("%s", source.path.c_str());
          auto *draw = ImGui::GetWindowDrawList();
          draw->PushClipRect(position, {position.x + nameWidth, position.y + ImGui::GetFrameHeight()}, true);
          draw->AddText({position.x, position.y + style.FramePadding.y}, ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
          draw->PopClipRect();
          if (showStatus) {
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(source.status.c_str());
            if (!source.diagnostic.empty()) ImGui::SetItemTooltip("%s", source.diagnostic.c_str());
          }
          ImGui::PopID();
        }
      }
      ImGui::EndTable();
    }
  }

  if (const auto selected = std::ranges::find(state.rows, selectedIfcSourceKey_, &IfcSourcesUiRow::key);
      selected != state.rows.end()) {
    const auto &source = *selected;
    ImGui::SeparatorText("Selected source");
    ImGui::TextWrapped("%s", source.path.c_str());
    if (!source.status.empty()) ImGui::TextDisabled("%s", source.status.c_str());
    if (!source.diagnostic.empty()) ImGui::TextWrapped("%s", source.diagnostic.c_str());
    ImGui::BeginDisabled(state.busy || source.busy || ifcSourcesRequest_.has_value());
    ImGui::SetNextItemWidth(-1.0f);
    const bool renameByEnter = ImGui::InputTextWithHint("##IfcSourceName", "Discipline name", &ifcSourceName_, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool canRename = ifcSourceName_.find_first_not_of(" \r\t\n") != std::string::npos && ifcSourceName_ != source.name;
    ImGui::BeginDisabled(!canRename);
    const bool renameClicked = ImGui::Button("Rename");
    ImGui::EndDisabled();
    if (canRename && (renameClicked || renameByEnter))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::Rename, .sourceKey = source.key, .name = ifcSourceName_});
    sameLineIfFits("Reload source");
    if (ImGui::Button("Reload source")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Reload, .sourceKey = source.key});
    if (ImGui::TreeNode("Relink source...")) {
      ImGui::SetNextItemWidth(-1.0f);
      const bool relinkByEnter = ImGui::InputTextWithHint("##IfcRelinkPath", "Replacement IFC file path",
          &ifcRelinkPath_, ImGuiInputTextFlags_EnterReturnsTrue);
      if (ImGui::IsItemEdited()) ifcRelinkPickerError_.clear();
      if (ImGui::Button("Browse replacement...")) {
        if (auto path = BrowseIfcSource(ifcRelinkPickerError_)) ifcRelinkPath_ = std::move(*path);
      }
      sameLineIfFits("Relink source");
      const bool canRelink = HasSourceExtension(ifcRelinkPath_, ".ifc");
      ImGui::BeginDisabled(!canRelink);
      const bool relinkClicked = ImGui::Button("Relink source");
      ImGui::EndDisabled();
      if (canRelink && (relinkClicked || relinkByEnter))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::Reload, .sourceKey = source.key, .path = ifcRelinkPath_});
      if (!ifcRelinkPickerError_.empty()) {
        ImGui::TextWrapped("%s", ifcRelinkPickerError_.c_str());
      } else if (!ifcRelinkPath_.empty() && !canRelink) {
        ImGui::TextWrapped("Choose an IFC (.ifc) file.");
      }
      ImGui::TreePop();
    }
    ImGui::EndDisabled();

    if (ImGui::TreeNodeEx("Units and placement", source.placed ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
      if (source.metresPerSourceUnit)
        ImGui::TextWrapped("%.12g metres per source unit (%s)", *source.metresPerSourceUnit,
                           source.unitManual ? "declared" : "IFC units");
      else
        ImGui::TextWrapped("Source length units are unavailable. Declare metres per source unit to place this model.");
      ImGui::TextWrapped("%s", source.coordinateEvidence.empty() ? "Coordinate evidence unavailable" : source.coordinateEvidence.c_str());
      if (!source.horizontalReference.empty())
        ImGui::TextWrapped("Map CRS: %s", source.horizontalReference.c_str());
      if (!source.horizontalReference.empty() || !source.verticalReference.empty())
        ImGui::TextWrapped("Map height reference: %s", source.verticalReference.empty() ? "Unknown" : source.verticalReference.c_str());
      if (source.mapMetresPerUnit)
        ImGui::TextWrapped("Map units: %.12g metres per unit", *source.mapMetresPerUnit);

      ImGui::BeginDisabled(state.busy || source.busy || ifcSourcesRequest_.has_value());
      ImGui::Checkbox("Declare source units", &ifcDeclareUnits_);
      if (ifcDeclareUnits_) {
        ImGui::TextUnformatted("Metres per source unit");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputDouble("##IfcDeclaredUnit", &ifcMetresPerSourceUnit_, 0.0, 0.0, "%.12g");
        ImGui::SetItemTooltip("Enter 0.001 for a model authored in millimetres.");
      }
      ImGui::TextUnformatted("Translation XYZ (project metres)");
      EditIfcVector("Translation", ifcTranslationMetres_);
      ImGui::TextUnformatted("Rotation XYZ (degrees)");
      ImGui::SetItemTooltip("Rotate about X, then Y, then Z in the right-handed Y-up project frame.");
      ifcRotationEdited_ |= EditIfcVector("Rotation", ifcRotationDegrees_);

      const bool validUnit = ifcDeclareUnits_ ? std::isfinite(ifcMetresPerSourceUnit_) && ifcMetresPerSourceUnit_ > 0.0
                                               : source.metresPerSourceUnit.has_value() && !source.unitManual;
      const auto finite = [](double value) { return std::isfinite(value); };
      const bool validTransform = std::ranges::all_of(ifcTranslationMetres_, finite) &&
          std::ranges::all_of(ifcRotationDegrees_, finite);
      if (!validUnit || !validTransform) ImGui::TextWrapped("Placement requires finite coordinates and known positive source units.");
      ImGui::BeginDisabled(!validUnit || !validTransform);
      if (ImGui::Button("Apply placement")) {
        auto placement = source.projectFromSourceMetres.value_or(glm::dmat4(1.0));
        if (ifcRotationEdited_) {
          const glm::dvec3 rotation(ifcRotationDegrees_[0], ifcRotationDegrees_[1], ifcRotationDegrees_[2]);
          placement = glm::mat4_cast(glm::dquat(glm::radians(rotation)));
        }
        placement[3] = {ifcTranslationMetres_[0], ifcTranslationMetres_[1], ifcTranslationMetres_[2], 1.0};
        queueIfcSourcesRequest({.command = IfcSourcesCommand::ApplyPlacement, .sourceKey = source.key,
                .projectFromSourceMetres = placement,
                .declaredMetresPerSourceUnit = ifcDeclareUnits_ ? std::optional{ifcMetresPerSourceUnit_} : std::nullopt});
      }
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
  }

  if (ImGui::SmallButton("Survey Registration...")) openSurveyRegistration();
  drawIfcSiteFrame();

  if (ImGui::CollapsingHeader("Federation workspace", ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##IfcWorkspacePath", "Workspace path (.vsrfederation)", &ifcWorkspacePath_);
    const bool validPath = HasSourceExtension(ifcWorkspacePath_, kIfcWorkspaceExtension);
    ImGui::BeginDisabled(!validPath);
    if (ImGui::Button("Open workspace")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Open, .path = ifcWorkspacePath_});
    sameLineIfFits("Save workspace");
    ImGui::BeginDisabled(state.rows.empty() && !state.site);
    if (ImGui::Button("Save workspace")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Save, .path = ifcWorkspacePath_});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!state.rows.empty() || state.site || !state.workspacePath.empty()) {
      sameLineIfFits("Close workspace");
      if (ImGui::Button("Close workspace")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Close});
    }
    ImGui::EndDisabled();
    if (!validPath) ImGui::TextWrapped("Enter a .vsrfederation path.");
  }
  if (ImGui::Button("Register site photograph")) openPhotoRegistration();
  ImGui::End();
}

void GuiManager::drawIfcSiteFrame() {
  if (!ImGui::CollapsingHeader("Site frame")) return;

  constexpr const char* heightDatumConfirmation = "Change site height datum";
  bool confirmHeightDatum{};
  const auto &state = ifcSourcesUiState_;
  if (state.site) {
    const auto &frame = state.site->frame;
    ImGui::TextWrapped("Projected CRS: %s", frame.horizontalReference.c_str());
    ImGui::TextWrapped("Vertical reference: %s", frame.verticalReference.empty() ? "Unknown" : frame.verticalReference.c_str());
    ImGui::TextWrapped("Origin (m): E %.12g, N %.12g, H %.12g",
        frame.originMetres[0], frame.originMetres[1], frame.originMetres[2]);
    ImGui::TextWrapped("Project +X: %.12g degrees from east toward north", frame.projectXAngleDegrees);
  }
  if (ImGui::TreeNodeEx("Frame definition", state.site ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    auto &draft = ifcSiteFrameDraft_;
    SiteTextInput("Projected horizontal CRS", draft.horizontalReference);
    SiteTextInput("Vertical reference (empty if unknown)", draft.verticalReference);
    ImGui::TextWrapped("Site origin East, North, Height (m)");
    EditIfcVector("Site origin", draft.originMetres, kSiteAxes);
    SiteNumberInput("Project +X angle (degrees)", draft.projectXAngleDegrees);
    ImGui::SetItemTooltip("Positive angles turn from easting toward northing. Project coordinates use +Y up.");
    const bool valid = HasSiteText(draft.horizontalReference) && FiniteSitePoint(draft.originMetres) &&
        std::isfinite(draft.projectXAngleDegrees);
    ImGui::BeginDisabled(!valid);
    if (ImGui::Button("Apply site frame")) {
      const bool changesHeightDatum = state.site &&
          util::NormalizeSiteReference(draft.verticalReference) !=
              util::NormalizeSiteReference(state.site->frame.verticalReference);
      const bool clearsOffsets = changesHeightDatum && std::ranges::any_of(state.site->layers,
          [](const auto& layer) { return layer.heightConversion.has_value(); });
      if (clearsOffsets) {
        ifcSiteFramePending_ = draft;
        ifcSiteFramePendingGeneration_ = state.documentGeneration;
        confirmHeightDatum = true;
      } else {
        queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteFrame, .siteFrame = draft});
      }
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::TreePop();
  }

  if (confirmHeightDatum) ImGui::OpenPopup(heightDatumConfirmation);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto workSize = ImGui::GetMainViewport()->WorkSize;
  const float dialogWidth = std::min(460.0f * dpi, workSize.x * 0.90f);
  ImGui::SetNextWindowSizeConstraints({dialogWidth, 0.0f}, {dialogWidth, workSize.y * 0.90f});
  if (ImGui::BeginPopupModal(heightDatumConfirmation, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (!ifcSiteFramePending_ || !state.site ||
        ifcSiteFramePendingGeneration_ != state.documentGeneration) {
      ifcSiteFramePending_.reset();
      ImGui::CloseCurrentPopup();
    } else {
      const auto currentDatum = util::NormalizeSiteReference(state.site->frame.verticalReference);
      const auto proposedDatum = util::NormalizeSiteReference(ifcSiteFramePending_->verticalReference);
      const auto affected = static_cast<size_t>(std::ranges::count_if(state.site->layers,
          [](const auto& layer) { return layer.heightConversion.has_value(); }));
      ImGui::TextWrapped("Apply the staged site frame and clear the documented height offsets for %zu layer%s?",
          affected, affected == 1 ? "" : "s");
      ImGui::TextWrapped("Current datum: %s", currentDatum.empty() ? "Unknown" : currentDatum.c_str());
      ImGui::TextWrapped("New datum: %s", proposedDatum.empty() ? "Unknown" : proposedDatum.c_str());
      ImGui::TextWrapped("These offsets were documented against the current site datum. "
                         "Height comparisons may be unavailable until offsets are documented for the new datum.");

      const float listHeight = std::min(static_cast<float>(std::min(affected, size_t{5})) *
          ImGui::GetTextLineHeightWithSpacing() * 3.5f, workSize.y * 0.35f);
      if (ImGui::BeginChild("##DatumHeightOffsets", {0.0f, listHeight}, ImGuiChildFlags_Borders)) {
        for (const auto& layer : state.site->layers) {
          if (!layer.heightConversion) continue;
          auto name = layer.name.empty() ? util::pathToUtf8(layer.path.filename()) : layer.name;
          if (name.empty()) name = layer.key;
          ImGui::TextWrapped("%s  (%+.12g m)", name.c_str(), layer.heightConversion->offsetMetres);
          ImGui::TextWrapped("%s", layer.heightConversion->method.c_str());
          ImGui::Spacing();
        }
      }
      ImGui::EndChild();
      const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
      ImGui::SetItemDefaultFocus();
      const auto& style = ImGui::GetStyle();
      constexpr const char* changeLabel = "Change datum and clear offsets";
      if (ImGui::GetContentRegionAvail().x >= ImGui::CalcTextSize("Cancel").x +
          ImGui::CalcTextSize(changeLabel).x + 4.0f * style.FramePadding.x + style.ItemSpacing.x)
        ImGui::SameLine();
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      const bool change = ImGui::Button(changeLabel);
      ImGui::EndDisabled();
      if (cancel || change) {
        if (change && !cancel)
          queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteFrame,
              .siteFrame = std::move(*ifcSiteFramePending_), .discardHeightConversions = true});
        ifcSiteFramePending_.reset();
        ImGui::CloseCurrentPopup();
      }
    }
    ImGui::EndPopup();
  }

  if (!state.site) return;
  if (ImGui::SmallButton("Open Site Map")) openIfcSiteMap();
  drawIfcTerrainPick();
  if (ImGui::TreeNode("Layer references")) {
    drawIfcSiteLayers(*state.site);
    ImGui::TreePop();
  }
  drawIfcSiteSection(*state.site);
  drawIfcSiteEarthworks(*state.site);
  if (ImGui::TreeNode("Control checks")) {
    drawIfcSiteChecks(*state.site);
    ImGui::TreePop();
  }
}

void GuiManager::drawIfcSiteEarthworks(const util::SiteWorkspace &site) {
  const auto& state = ifcSourcesUiState_;
  if (!ImGui::TreeNodeEx("Cut and fill", state.earthworks ? ImGuiTreeNodeFlags_DefaultOpen : 0)) return;
  if (!ifcEarthworksPanel_) {
    ifcEarthworksPanel_ = std::make_shared<IfcEarthworksPanelState>();
    if (state.earthworks)
      ifcEarthworksPanel_->draft = {state.earthworksExistingLayerKey, state.earthworksProposedLayerKey,
          state.earthworks->settings};
  }
  auto& panel = *ifcEarthworksPanel_;
  auto& draft = panel.draft;
  auto& settings = draft.settings;
  const bool pending = ifcSourcesRequest_.has_value();
  const auto findTerrain = [&](std::string_view key) -> const IfcEarthworksTerrainUi* {
    const auto found = std::ranges::find(state.earthworksTerrainLayers, key, &IfcEarthworksTerrainUi::key);
    return found == state.earthworksTerrainLayers.end() ? nullptr : &*found;
  };
  const auto findLayer = [&](std::string_view key) -> const util::SiteLayer* {
    const auto found = std::ranges::find(site.layers, key, &util::SiteLayer::key);
    return found == site.layers.end() ? nullptr : &*found;
  };
  const auto sameLineIfFits = [](const char* label) {
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const float width = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + width <= right) ImGui::SameLine();
  };
  const auto drawRole = [&](const char* label, std::string& key, std::string_view otherKey) {
    ImGui::PushID(label);
    ImGui::TextUnformatted(label);
    const auto* active = findTerrain(key) ? findLayer(key) : nullptr;
    ImGui::SetNextItemWidth(-1.0f);
    bool changed{};
    if (ImGui::BeginCombo("##GroundLayer", active ? active->name.c_str() : "Select loaded ground")) {
      for (const auto& terrain : state.earthworksTerrainLayers) {
        const auto* layer = findLayer(terrain.key);
        if (!layer) continue;
        ImGui::PushID(terrain.key.c_str());
        ImGui::BeginDisabled(terrain.key == otherKey);
        if (ImGui::Selectable(layer->name.c_str(), key == terrain.key)) {
          key = terrain.key;
          changed = true;
        }
        ImGui::SetItemTooltip("%s", util::pathToUtf8(layer->path).c_str());
        ImGui::EndDisabled();
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    ImGui::PopID();
    return changed;
  };

  if (state.earthworksTerrainLayers.size() < 2)
    ImGui::TextWrapped("Load two Ground (DTM) rasters with a verified site height reference.");
  ImGui::BeginDisabled(state.busy || state.earthworksBusy || pending);
  const bool changedExisting = drawRole("Existing ground", draft.existingLayerKey, draft.proposedLayerKey);
  const bool changedProposed = drawRole("Proposed ground", draft.proposedLayerKey, draft.existingLayerKey);
  const auto* existing = findTerrain(draft.existingLayerKey);
  const auto* proposed = findTerrain(draft.proposedLayerKey);
  const bool havePair = existing && proposed && existing != proposed;
  const auto overlap = havePair ? EarthworksOverlap(existing, proposed) : std::nullopt;
  ImGui::BeginDisabled(!havePair);
  if (ImGui::SmallButton("Swap existing and proposed"))
    std::swap(draft.existingLayerKey, draft.proposedLayerKey);
  ImGui::EndDisabled();
  sameLineIfFits("Use raster overlap");
  ImGui::BeginDisabled(!overlap.has_value());
  const bool resetBoundary = ImGui::SmallButton("Use raster overlap");
  ImGui::SetItemTooltip("Replace the boundary with the overlap of the two raster extents.");
  ImGui::EndDisabled();
  if (overlap && (resetBoundary || (settings.boundaryMetres.empty() && (changedExisting || changedProposed)))) {
    const auto [west, south, east, north] = *overlap;
    settings.boundaryMetres = {{west, south}, {east, south}, {east, north}, {west, north}};
  }
  if (havePair && !overlap)
    ImGui::TextWrapped("The loaded raster bounds have no overlap. A boundary can still show unknown area.");

  if (ImGui::TreeNodeEx("Boundary vertices", settings.boundaryMetres.empty() && havePair ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
    auto& vertices = settings.boundaryMetres;
    ImGui::TextWrapped("Enter ordered East and North coordinates in metres. The last vertex connects to the first.");
    const bool canAppend = vertices.size() < geometry::kMaxTerrainEarthworksBoundaryVertices;
    ImGui::BeginDisabled(!canAppend);
    if (ImGui::SmallButton("Add vertex")) {
      const std::array<double, 2> start{site.frame.originMetres[0], site.frame.originMetres[1]};
      vertices.push_back(vertices.empty() ? start : vertices.back());
    }
    sameLineIfFits("Append viewport pick");
    ImGui::BeginDisabled(!state.siteSectionPickedProjectMetres || vertices.size() >= geometry::kMaxTerrainEarthworksBoundaryVertices);
    if (ImGui::SmallButton("Append viewport pick") && state.siteSectionPickedProjectMetres) {
      const auto position = util::SiteCoordinates(site.frame, *state.siteSectionPickedProjectMetres);
      vertices.push_back({position[0], position[1]});
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    const float rows = static_cast<float>(std::min<size_t>(6, vertices.size()));
    const ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchSame |
        (vertices.size() > 6 ? ImGuiTableFlags_ScrollY : ImGuiTableFlags_None);
    if (!vertices.empty() && ImGui::BeginTable("##EarthworksBoundary", 3, flags,
            {0, (rows + 1.0f) * (ImGui::GetFrameHeight() + ImGui::GetStyle().CellPadding.y * 2.0f)})) {
      ImGui::TableSetupColumn("East (m)");
      ImGui::TableSetupColumn("North (m)");
      ImGui::TableSetupColumn("##Remove", ImGuiTableColumnFlags_WidthFixed,
          ImGui::CalcTextSize("Remove").x + ImGui::GetStyle().FramePadding.x * 2.0f);
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      std::optional<size_t> remove;
      for (size_t index = 0; index < vertices.size(); ++index) {
        ImGui::PushID(static_cast<int>(index));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputDouble("##East", &vertices[index][0], 0.0, 0.0, "%.15g");
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputDouble("##North", &vertices[index][1], 0.0, 0.0, "%.15g");
        ImGui::TableNextColumn();
        if (ImGui::SmallButton("Remove")) remove = index;
        ImGui::PopID();
      }
      ImGui::EndTable();
      if (remove) vertices.erase(vertices.begin() + static_cast<std::ptrdiff_t>(*remove));
    }
    ImGui::TreePop();
  }
  if (settings.boundaryMetres.size() < 3)
    ImGui::TextWrapped("The analysis boundary needs at least three vertices.");
  if (ImGui::BeginTable("##EarthworksSettings", 2, ImGuiTableFlags_SizingStretchSame)) {
    ImGui::TableNextColumn();
    SiteNumberInput("Grid spacing (m)", settings.cellSizeMetres);
    ImGui::SetItemTooltip("Map cell size in projected metres.");
    ImGui::TableNextColumn();
    SiteNumberInput("Tolerance (m)", settings.toleranceMetres);
    ImGui::SetItemTooltip("Depths at or below this absolute difference contribute zero volume.");
    ImGui::EndTable();
  }
  const bool finiteBoundary = settings.boundaryMetres.size() >= 3 &&
      std::ranges::all_of(settings.boundaryMetres, [](const auto& vertex) {
        return std::isfinite(vertex[0]) && std::isfinite(vertex[1]);
      });
  const bool validSpacing = settings.cellSizeMetres > 0.0 && std::isfinite(settings.cellSizeMetres);
  const bool validTolerance = settings.toleranceMetres >= 0.0 && std::isfinite(settings.toleranceMetres);
  bool gridFits = false;
  if (finiteBoundary && validSpacing) {
    const auto [west, south, east, north] = EarthworksBoundaryBounds(settings.boundaryMetres);
    const auto columns = std::ceil((east - west) / settings.cellSizeMetres);
    const auto rows = std::ceil((north - south) / settings.cellSizeMetres);
    gridFits = columns > 0.0 && rows > 0.0 && columns * rows <= geometry::kMaxTerrainEarthworksGridCells;
    if (columns > 0.0 && rows > 0.0 && !gridFits)
      ImGui::TextWrapped("Increase grid spacing to fit %zu reporting cells.", geometry::kMaxTerrainEarthworksGridCells);
  }
  ImGui::BeginDisabled(!havePair || !finiteBoundary || !gridFits || !validTolerance);
  if (ImGui::Button("Run comparison"))
    queueIfcSourcesRequest({.command = IfcSourcesCommand::AnalyzeEarthworks, .earthworks = draft});
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (state.earthworksBusy) {
    sameLineIfFits("Cancel comparison");
    ImGui::BeginDisabled(pending);
    if (ImGui::Button("Cancel comparison"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::CancelEarthworks});
    ImGui::EndDisabled();
  }
  if (!state.earthworksDiagnostic.empty()) {
    if (state.earthworksDiagnosticIsError) ImGui::PushStyleColor(ImGuiCol_Text, kSectionGapColor);
    ImGui::TextWrapped("%s", state.earthworksDiagnostic.c_str());
    if (state.earthworksDiagnosticIsError) ImGui::PopStyleColor();
  }

  if (const auto& result = state.earthworks) {
    ImGui::SeparatorText("Comparison result");
    const auto* appliedExisting = findLayer(state.earthworksExistingLayerKey);
    const auto* appliedProposed = findLayer(state.earthworksProposedLayerKey);
    ImGui::TextWrapped("Existing  %s", appliedExisting ? appliedExisting->name.c_str() : state.earthworksExistingLayerKey.c_str());
    ImGui::TextWrapped("Proposed  %s", appliedProposed ? appliedProposed->name.c_str() : state.earthworksProposedLayerKey.c_str());
    ImGui::TextWrapped("Applied volume tolerance  %.7g m", result->settings.toleranceMetres);
    const auto& totals = result->totals;
    if (ImGui::BeginTable("##EarthworksTotals", 2, ImGuiTableFlags_SizingStretchSame)) {
      ImGui::TableNextColumn();
      ImGui::TextWrapped("Cut  %.9g m³", totals.cutCubicMetres);
      ImGui::TableNextColumn();
      ImGui::TextWrapped("Fill  %.9g m³", totals.fillCubicMetres);
      ImGui::TableNextColumn();
      ImGui::TextWrapped("Net (fill − cut)  %+.9g m³", totals.fillCubicMetres - totals.cutCubicMetres);
      ImGui::TableNextColumn();
      ImGui::TextWrapped("Boundary  %.9g m²", totals.boundaryAreaSquareMetres);
      ImGui::TableNextColumn();
      ImGui::TextWrapped("Covered  %.9g m²", totals.coveredAreaSquareMetres);
      ImGui::TableNextColumn();
      ImGui::TextWrapped("Unknown  %.9g m²", totals.unknownAreaSquareMetres);
      ImGui::EndTable();
    }
    DrawEarthworksMap(*result, panel.selectedCell);
    if (ImGui::TreeNode("Export comparison")) {
      ImGui::BeginDisabled(state.busy || state.earthworksBusy || ifcSourcesRequest_.has_value());
      if (SiteTextInput("JSON destination", panel.exportPath)) panel.exportError.clear();
      if (ImGui::SmallButton("Choose JSON path...")) {
        try {
          auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
          if (const auto path = PickNativeEarthworksReportPath(owner)) {
            panel.exportPath = util::pathToUtf8(*path);
            panel.exportError.clear();
          }
        } catch (const std::exception& error) {
          panel.exportError = error.what();
        }
      }
      sameLineIfFits("Export cut-and-fill report");
      ImGui::BeginDisabled(!HasSourceExtension(panel.exportPath, ".json"));
      if (ImGui::SmallButton("Export cut-and-fill report"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::ExportEarthworks,
            .path = panel.exportPath, .earthworksRevision = state.earthworksRevision});
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      if (!panel.exportError.empty()) ImGui::TextWrapped("%s", panel.exportError.c_str());
      ImGui::TreePop();
    }
  }
  ImGui::TreePop();
}

void GuiManager::drawIfcSectionGeology(const util::SiteWorkspace& site) {
  const auto& state = ifcSourcesUiState_;
  auto& panel = *ifcSectionGeologyPanel_;
  if (!ImGui::TreeNode("Geology evidence")) return;

  const bool busy = state.busy || state.siteSectionGeologyBusy || ifcSourcesRequest_.has_value();
  if (site.section) {
    const double applied = site.section->geologyHalfWidthMetres;
    if (panel.appliedHalfWidth != applied) {
      panel.appliedHalfWidth = applied;
      panel.halfWidth = applied;
    }
    ImGui::BeginDisabled(busy);
    SiteNumberInput("Borehole corridor half-width (m)", panel.halfWidth);
    ImGui::SetItemTooltip("Positive offsets are left looking from A toward B. Interpreted surfaces are cut on A–B.");
    const bool valid = std::isfinite(panel.halfWidth) && panel.halfWidth >= 0.0;
    ImGui::BeginDisabled(!valid || panel.halfWidth == applied);
    if (ImGui::SmallButton("Apply borehole corridor")) {
      auto section = *site.section;
      section.geologyHalfWidthMetres = panel.halfWidth;
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteSection, .siteSection = std::move(section)});
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!valid) ImGui::TextWrapped("Use a finite, nonnegative half-width.");
  } else if (!state.siteSectionGeologyLayers.empty()) {
    ImGui::TextWrapped("Create A–B under Section line to project the geology evidence.");
  }

  if (state.siteSectionGeologyBusy) ImGui::TextWrapped("Projecting geology evidence…");
  if (!state.siteSectionGeologyDiagnostic.empty()) ImGui::TextWrapped("%s", state.siteSectionGeologyDiagnostic.c_str());
  if (const auto& result = panel.result) {
    size_t collars{}, surfaces{};
    for (const auto& dataset : result->datasets) {
      collars += dataset.boreholes.size();
      surfaces += dataset.surfaces.size();
    }
    ImGui::TextWrapped("%zu boreholes in ±%.9g m · %zu interpreted surfaces intersect A–B",
        collars, result->halfWidthMetres, surfaces);
    if (!panel.traces.empty() && ImGui::TreeNode("Plotted geology records")) {
      if (ImGui::BeginChild("Records", {0, ImGui::GetTextLineHeightWithSpacing() * 7.0f}, ImGuiChildFlags_Borders)) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(panel.traces.size()));
        while (clipper.Step()) {
          for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
            const auto row = static_cast<size_t>(index);
            const auto label = GeologyTraceName(*result, panel.traces[row]);
            ImGui::PushID(index);
            if (ImGui::Selectable(label.c_str(), panel.selected == row)) panel.selected = row;
            ImGui::SetItemTooltip("%s", label.c_str());
            ImGui::PopID();
          }
        }
      }
      ImGui::EndChild();
      ImGui::TreePop();
    }
  }

  if (ImGui::TreeNodeEx("Register geology file",
          state.siteSectionGeologyLayers.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
    ImGui::BeginDisabled(busy || site.layers.size() >= util::kMaxSiteLayers);
    if (SiteTextInput("Geology file path", panel.path)) panel.pickerError.clear();
    if (ImGui::SmallButton("Browse geology...")) {
      try {
        auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
        if (const auto path = PickNativeSiteGeologyPath(owner)) {
          panel.path = util::pathToUtf8(*path);
          panel.pickerError.clear();
        }
      } catch (const std::exception& error) {
        panel.pickerError = error.what();
      }
    }
    if (!panel.pickerError.empty()) ImGui::TextWrapped("%s", panel.pickerError.c_str());
    SiteTextInput("Geology layer name (optional)", panel.name);
    bool convert = panel.heightConversion.has_value();
    const bool knownSiteHeight = HasSiteText(site.frame.verticalReference);
    ImGui::BeginDisabled(!knownSiteHeight);
    if (ImGui::Checkbox("Apply a documented offset to site datum", &convert)) {
      if (convert) panel.heightConversion.emplace();
      else panel.heightConversion.reset();
    }
    if (auto& conversion = panel.heightConversion) {
      SiteNumberInput("Add to source elevation (m)", conversion->offsetMetres);
      SiteTextInput("Offset method or evidence", conversion->method);
    }
    ImGui::EndDisabled();
    const bool offsetValid = !panel.heightConversion || (knownSiteHeight &&
        std::isfinite(panel.heightConversion->offsetMetres) && HasSiteText(panel.heightConversion->method));
    ImGui::BeginDisabled(!HasSourceExtension(panel.path, ".vsrgeology") || !offsetValid);
    if (ImGui::Button("Register geology")) {
      queueIfcSourcesRequest({.command = IfcSourcesCommand::AddSiteLayer, .path = panel.path,
          .siteLayer = util::SiteLayer{.name = panel.name, .kind = util::SiteLayerKind::Geology,
                                     .heightConversion = panel.heightConversion}});
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::TreePop();
  }

  for (const auto& row : state.siteSectionGeologyLayers) {
    const auto layer = std::ranges::find(site.layers, row.key, &util::SiteLayer::key);
    if (layer == site.layers.end()) continue;
    ImGui::PushID(row.key.c_str());
    if (ImGui::TreeNodeEx("GeologySource", 0, "%s", layer->name.c_str())) {
      ImGui::TextWrapped("File  %s", util::pathToUtf8(layer->path).c_str());
      if (!row.diagnostic.empty()) ImGui::TextWrapped("%s", row.diagnostic.c_str());
      if (const auto& data = row.data) {
        const auto& refs = data->verticalReference;
        ImGui::TextWrapped("Horizontal reference  %s", data->horizontalReference.c_str());
        ImGui::TextWrapped("Height reference  %s", refs.c_str());
        ImGui::TextWrapped("Metres per source unit  %.9g horizontal · %.9g elevation · %.9g depth",
            data->horizontalMetresPerUnit, data->elevationMetresPerUnit, data->depthMetresPerUnit);
        ImGui::TextWrapped("SHA-256  %s", data->fingerprint.digest.c_str());
        ImGui::TextWrapped("%zu borehole records · %zu interpreted surfaces", data->boreholes.size(), data->surfaces.size());
        if (!data->diagnostics.empty() && ImGui::TreeNodeEx("GeologyDiagnostics", 0, "Import diagnostics (%zu)", data->diagnostics.size())) {
          if (ImGui::BeginChild("Diagnostics", {0, ImGui::GetTextLineHeightWithSpacing() * 5.0f}, ImGuiChildFlags_Borders)) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(data->diagnostics.size()));
            while (clipper.Step()) {
              for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
                const auto& warning = data->diagnostics[static_cast<size_t>(index)];
                ImGui::Text("%s · %s", warning.record.c_str(), warning.message.c_str());
                ImGui::SetItemTooltip("%s\n%s", warning.record.c_str(), warning.message.c_str());
              }
            }
          }
          ImGui::EndChild();
          ImGui::TreePop();
        }
      }
      if (panel.result) {
        const auto projected = std::ranges::find_if(panel.result->datasets, [&](const auto& dataset) {
          return dataset.input.layerKey == row.key;
        });
        if (projected != panel.result->datasets.end() && !projected->diagnostic.empty())
          ImGui::TextWrapped("%s", projected->diagnostic.c_str());
      }
      ImGui::BeginDisabled(busy);
      if (ImGui::SmallButton("Remove geology layer"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteLayer, .sourceKey = row.key});
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
    ImGui::PopID();
  }
  ImGui::TreePop();
}

void GuiManager::drawIfcSiteSection(const util::SiteWorkspace &site) {
  if (!ImGui::TreeNodeEx("Site section", site.section ? ImGuiTreeNodeFlags_DefaultOpen : 0)) return;
  const auto &state = ifcSourcesUiState_;
  const auto &profile = state.siteSectionProfile;
  if (!ifcSectionGeologyPanel_) ifcSectionGeologyPanel_ = std::make_shared<IfcSectionGeologyPanelState>();
  auto& geologyPanel = *ifcSectionGeologyPanel_;
  if (geologyPanel.result != state.siteSectionGeology) {
    geologyPanel.result = state.siteSectionGeology;
    geologyPanel.traces = geologyPanel.result ? SectionGeologyTraces(*geologyPanel.result) : std::vector<GeologyTrace>{};
    geologyPanel.selected.reset();
  }
  const bool haveGeology = !state.siteSectionGeologyLayers.empty();
  if (profile) {
    const auto* survey = state.siteSectionSurvey.get();
    const auto selectedObservation = [&]() -> const util::SurveySectionObservation* {
      return survey && ifcSiteSectionSelectedSample_ ? FindSectionObservation(*survey, *ifcSiteSectionSelectedSample_) : nullptr;
    };
    ImGui::TextWrapped("Terrain  %s", profile->terrainName.c_str());
    ImGui::TextWrapped("Section length  %.9g m", profile->lengthMetres);
    ImGui::TextWrapped("Site vertical reference  %s",
        profile->verticalReference.empty() ? "Unknown" : profile->verticalReference.c_str());
    if (profile->terrain.empty()) ImGui::TextWrapped("No terrain elevations are available along this section.");
    if (profile->ifc.empty()) ImGui::TextWrapped("No IFC intersections are available for this section.");
    const bool unresolvedTerrain = !profile->terrain.empty() && !profile->terrainHeightQualified;
    const bool unresolvedIfc = !profile->ifc.empty() && !profile->ifcHeightsQualified;
    if (unresolvedTerrain || unresolvedIfc) {
      ImGui::PushStyleColor(ImGuiCol_Text, kSectionGapColor);
      ImGui::TextWrapped("Vertical alignment is unresolved for %s. A height difference requires both sources to share the site reference.",
          unresolvedTerrain && unresolvedIfc ? "terrain and IFC" : unresolvedTerrain ? "terrain" : "one or more IFC sources");
      ImGui::PopStyleColor();
    }
    if (!profile->diagnostic.empty()) ImGui::TextWrapped("%s", profile->diagnostic.c_str());
    if (state.siteSectionSurveyBusy) ImGui::TextWrapped("Projecting registered survey observations…");
    if (!state.siteSectionSurveyDiagnostic.empty()) ImGui::TextWrapped("%s", state.siteSectionSurveyDiagnostic.c_str());
    if (survey) {
      ImGui::TextWrapped("%zu of %zu measured points within ±%.9g m of the section",
          survey->observations.size(), survey->cloud->samples.size(), survey->halfWidthMetres);
    }
    if (ImGui::TreeNodeEx("Section layers", survey || haveGeology ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
      const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
      const auto sameLineIfFits = [&](const char* next) {
        const float itemWidth = ImGui::GetFrameHeight() + ImGui::CalcTextSize(next).x + ImGui::GetStyle().ItemInnerSpacing.x;
        if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + itemWidth <= right) ImGui::SameLine();
      };
      ImGui::Checkbox("Terrain profile", &ifcSiteSectionShowTerrain_);
      sameLineIfFits("IFC intersections");
      ImGui::Checkbox("IFC intersections", &ifcSiteSectionShowIfc_);
      if (survey) {
        ImGui::Checkbox("Measured survey points", &ifcSiteSectionShowSurvey_);
        sameLineIfFits("IFC deviation evidence");
        ImGui::BeginDisabled(!survey->deviation);
        ImGui::Checkbox("IFC deviation evidence", &ifcSiteSectionShowDeviation_);
        ImGui::EndDisabled();
        if (!survey->deviation && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
          ImGui::SetTooltip("Run Analyze deviations in Survey Registration to enable IFC deviation evidence.");
      }
      if (haveGeology) {
        ImGui::Checkbox("Measured boreholes", &geologyPanel.showBoreholes);
        sameLineIfFits("Interpreted surfaces");
        ImGui::Checkbox("Interpreted surfaces", &geologyPanel.showInterpretations);
      }
      ImGui::TreePop();
    }
    if (haveGeology && ImGui::TreeNode("Section zoom")) {
      ImGui::TextUnformatted("Station zoom");
      ImGui::SetNextItemWidth(-FLT_MIN);
      ImGui::SliderFloat("##SectionStationZoom", &geologyPanel.zoom, 1.0f, 12.0f, "%.1f×", ImGuiSliderFlags_AlwaysClamp);
      if (geologyPanel.zoom > 1.0f) {
        ImGui::TextUnformatted("Pan along A–B");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::SliderFloat("##SectionStationPan", &geologyPanel.pan, 0.0f, 100.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
      }
      if (ImGui::SmallButton("Fit section")) {
        geologyPanel.zoom = 1.0f;
        geologyPanel.pan = 50.0f;
      }
      ImGui::TreePop();
    }
    const SectionLayerVisibility layers{ifcSiteSectionShowTerrain_, ifcSiteSectionShowIfc_,
        survey && ifcSiteSectionShowSurvey_, survey && survey->deviation && ifcSiteSectionShowDeviation_};
    const double stationSpan = haveGeology ? 1.0 / geologyPanel.zoom : 1.0;
    const SectionGeologyPlot geology{geologyPanel.result.get(), geologyPanel.traces, geologyPanel.selected,
        haveGeology && geologyPanel.showBoreholes, haveGeology && geologyPanel.showInterpretations,
        0.01 * geologyPanel.pan * (1.0 - stationSpan), stationSpan};
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    if (auto locate = DrawSiteSectionProfile(*profile, state.siteSectionProbe, site.frame.originMetres[2], layers,
                                           survey, selectedObservation(), geology)) {
      if (locate->surveySampleIndex) {
        ifcSiteSectionSelectedSample_ = locate->surveySampleIndex;
        ifcSiteSectionSurveySample_ = *locate->surveySampleIndex;
      } else if (layers.terrain || layers.ifc) {
        queueIfcSourcesRequest({.command = IfcSourcesCommand::LocateSiteSection, .siteSectionLocate = *locate});
      }
    }
    ImGui::EndDisabled();
    if (geologyPanel.result && geologyPanel.selected && *geologyPanel.selected < geologyPanel.traces.size()) {
      const auto& trace = geologyPanel.traces[*geologyPanel.selected];
      ImGui::SeparatorText("Selected geology evidence");
      DrawGeologyEvidence(*geologyPanel.result, trace, true);
      if (ImGui::SmallButton("Clear geology selection")) geologyPanel.selected.reset();
    }
    const char *heightLabel = profile->terrainHeightQualified ? "elevation" : "working height";
    const auto showEndpointHeight = [&](const char *endpoint, double distance) {
      if (const auto elevation = TerrainSectionHeight(*profile, distance))
        ImGui::TextWrapped("%s terrain %s  %.9g m", endpoint, heightLabel, *elevation);
      else
        ImGui::TextWrapped("%s terrain height  Unavailable", endpoint);
    };
    showEndpointHeight("Start", 0.0);
    showEndpointHeight("End", profile->lengthMetres);
    if (state.siteSectionProbe) DrawSiteSectionProbe(*state.siteSectionProbe);
    if (survey) {
      if (survey->observations.empty()) ImGui::TextWrapped("No registered survey observations inside this corridor.");
      if (!survey->observations.empty()) {
        ImGui::TextUnformatted("Original survey sample index");
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputScalar("##SectionSurveySample", ImGuiDataType_U32, &ifcSiteSectionSurveySample_))
          ifcSiteSectionSelectedSample_ = ifcSiteSectionSurveySample_;
        if (ImGui::SmallButton("Inspect sample")) ifcSiteSectionSelectedSample_ = ifcSiteSectionSurveySample_;
        if (const auto* hit = selectedObservation()) {
          DrawSectionSurveyObservation(*survey, *hit);
          ImGui::BeginDisabled(state.busy || state.siteSectionSurveyBusy || ifcSourcesRequest_.has_value());
          if (ImGui::Button("Frame measured sample"))
            queueIfcSourcesRequest({.command = IfcSourcesCommand::LocateSiteSection,
                .siteSectionLocate = IfcSiteSectionLocate{.revision = profile->revision,
                    .stationMetres = hit->stationMetres, .elevationMetres = hit->elevationMetres,
                    .surveySampleIndex = hit->sampleIndex, .surveyRevision = state.siteSectionSurveyRevision}});
          ImGui::EndDisabled();
        } else if (ifcSiteSectionSelectedSample_) {
          ImGui::TextWrapped("This original sample is outside the projected corridor or unavailable.");
        }
      }
      if (ImGui::TreeNode("Export section survey")) {
        const bool busy = state.busy || state.siteSectionSurveyBusy || ifcSourcesRequest_.has_value();
        const bool showExportRows = (layers.survey || layers.deviation) && !survey->observations.empty();
        ImGui::BeginDisabled(busy || !showExportRows);
        if (SiteTextInput("CSV destination", ifcSiteSectionExportPath_)) ifcSiteSectionExportError_.clear();
        if (ImGui::SmallButton("Choose CSV path...")) {
          try {
            auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
            if (const auto path = PickNativeSurveySectionCsvPath(owner)) {
              ifcSiteSectionExportPath_ = util::pathToUtf8(*path);
              ifcSiteSectionExportError_.clear();
            }
          } catch (const std::exception& error) {
            ifcSiteSectionExportError_ = error.what();
          }
        }
        ImGui::BeginDisabled(!HasSourceExtension(ifcSiteSectionExportPath_, ".csv"));
        if (ImGui::Button("Export survey observations"))
          queueIfcSourcesRequest({.command = IfcSourcesCommand::ExportSiteSectionObservations,
              .path = ifcSiteSectionExportPath_, .siteSectionLocate = IfcSiteSectionLocate{
                  .revision = profile->revision, .surveyRevision = state.siteSectionSurveyRevision},
              .sectionSurveyMatchedOnly = !layers.survey && layers.deviation});
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        if (!ifcSiteSectionExportError_.empty()) ImGui::TextWrapped("%s", ifcSiteSectionExportError_.c_str());
        if (layers.survey) ImGui::TextWrapped("The CSV includes all projected observations in the corridor.");
        else if (layers.deviation) ImGui::TextWrapped("The CSV includes projected observations with IFC candidates.");
        ImGui::TreePop();
      }
    }
  } else if (site.section) {
    ImGui::TextWrapped("Preparing the saved section profile.");
  }

  drawIfcSectionGeology(site);
  if (ImGui::TreeNodeEx("Section line", site.section ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
    auto &draft = ifcSiteSectionDraft_;
    const auto loaded = [&](const util::SiteLayer &layer) {
      const auto stats = std::ranges::find(state.terrainLayers, layer.key, &IfcTerrainLayerUiState::key);
      return layer.terrain && layer.terrain->raster && stats != state.terrainLayers.end() && stats->totalSamples > 0;
    };
    const auto terrain = std::ranges::find(site.layers, draft.terrainLayerKey, &util::SiteLayer::key);
    const bool validTerrain = terrain != site.layers.end() && loaded(*terrain);
    const bool anyLoadedTerrain = std::ranges::any_of(site.layers, loaded);

    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    if (anyLoadedTerrain) {
      ImGui::TextUnformatted("Terrain layer");
      ImGui::SetNextItemWidth(-1.0f);
      const char *caption = validTerrain ? terrain->name.c_str() : "Select a loaded terrain layer";
      if (ImGui::BeginCombo("##IfcSiteSectionTerrain", caption)) {
        for (const auto &layer : site.layers) {
          if (!loaded(layer)) continue;
          ImGui::PushID(layer.key.c_str());
          const bool current = layer.key == draft.terrainLayerKey;
          if (ImGui::Selectable(layer.name.c_str(), current)) draft.terrainLayerKey = layer.key;
          if (current) ImGui::SetItemDefaultFocus();
          ImGui::PopID();
        }
        ImGui::EndCombo();
      }

      const auto endpoint = [&](const char *label, std::array<double, 2> &en) {
        ImGui::PushID(label);
        ImGui::TextUnformatted(label);
        SiteNumberInput("Easting (m)", en[0]);
        SiteNumberInput("Northing (m)", en[1]);
        ImGui::BeginDisabled(!state.siteSectionPickedProjectMetres);
        if (ImGui::Button("Use viewport pick") && state.siteSectionPickedProjectMetres) {
          const auto point = util::SiteCoordinates(site.frame, *state.siteSectionPickedProjectMetres);
          en = {point[0], point[1]};
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Use the latest terrain or IFC pick for this endpoint.");
        ImGui::PopID();
      };
      const bool columns = ImGui::GetContentRegionAvail().x >= 24.0f * ImGui::GetFontSize() &&
          ImGui::BeginTable("SectionEndpoints", 2, ImGuiTableFlags_SizingStretchSame);
      if (columns) ImGui::TableNextColumn();
      endpoint("Start (A)", draft.startEastNorthMetres);
      if (columns) ImGui::TableNextColumn();
      endpoint("End (B)", draft.endEastNorthMetres);
      if (columns) ImGui::EndTable();
      SiteNumberInput("Corridor half-width (m)", draft.surveyHalfWidthMetres);
      ImGui::SetItemTooltip("The corridor extends this far on each side of A–B. Positive offsets are left looking toward B.");

      const auto &a = draft.startEastNorthMetres;
      const auto &b = draft.endEastNorthMetres;
      const double length = std::hypot(b[0] - a[0], b[1] - a[1]);
      const bool changed = !site.section || draft != *site.section;
      const auto currentTerrain = std::ranges::find(site.layers, draft.terrainLayerKey, &util::SiteLayer::key);
      const bool endpointsValid = std::isfinite(length) && length > 1e-6;
      const bool corridorValid = std::isfinite(draft.surveyHalfWidthMetres) && draft.surveyHalfWidthMetres >= 0.0;
      const bool usable = currentTerrain != site.layers.end() && loaded(*currentTerrain) && endpointsValid && corridorValid;
      ImGui::BeginDisabled(!usable || !changed);
      if (ImGui::Button(site.section ? "Apply section line" : "Create section"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteSection, .siteSection = draft});
      ImGui::EndDisabled();
      if (!endpointsValid && !draft.terrainLayerKey.empty())
        ImGui::TextWrapped("Use distinct, finite start and end coordinates.");
      if (!corridorValid) ImGui::TextWrapped("Use a finite, nonnegative corridor half-width.");
      if (site.section) {
        ImGui::BeginDisabled(!usable);
        if (ImGui::Button(changed ? "Swap drafted endpoints" : "Reverse section")) {
          std::swap(draft.startEastNorthMetres, draft.endEastNorthMetres);
          if (!changed) queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteSection, .siteSection = draft});
        }
        ImGui::EndDisabled();
      }
    } else {
      ImGui::TextWrapped("Load a raster window under Layer references to create a site section.");
    }
    if (site.section && ImGui::SmallButton("Clear section"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteSection});
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  ImGui::TreePop();
}

void GuiManager::drawIfcSiteSectionOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection) const {
  const auto &profile = ifcSourcesUiState_.siteSectionProfile;
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || !ifcSourcesVisible_ || !profile ||
      clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;
  auto *viewport = ImGui::GetMainViewport();
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  const glm::dvec2 viewportSize(viewport->Size.x, viewport->Size.y);
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  const ImRect bounds(min, max);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto world = [](const util::SitePoint &point) { return glm::dvec3{point[0], point[1], point[2]}; };
  const auto screen = [&](const renderer::MeasurementProjectedPoint &point) {
    return ImVec2{viewport->Pos.x + static_cast<float>(point.screenPixels.x),
                  viewport->Pos.y + static_cast<float>(point.screenPixels.y)};
  };
  const auto marker = [&](glm::dvec3 position, ImU32 color, const char *label, bool preferLeft = false) {
    const auto point = renderer::ProjectMeasurementPoint(viewProjection, viewportSize, position);
    if (!point) return;
    const auto pixel = screen(*point);
    if (!bounds.Contains(pixel)) return;
    draw->AddCircleFilled(pixel, 6.0f * dpi, kSectionMarkerBackground);
    draw->AddCircleFilled(pixel, 3.5f * dpi, color);
    if (label) {
      const auto textSize = ImGui::CalcTextSize(label);
      const bool rightFits = pixel.x + 12.0f * dpi + textSize.x <= max.x;
      const bool leftFits = pixel.x - 12.0f * dpi - textSize.x >= min.x;
      const float x = (!preferLeft && rightFits) || !leftFits ? pixel.x + 10.0f * dpi : pixel.x - textSize.x - 10.0f * dpi;
      const float y = pixel.y - textSize.y * 0.5f;
      draw->AddRectFilled({x - dpi * 3.0f, y - dpi}, {x + textSize.x + dpi * 3.0f, y + textSize.y + dpi},
          kSectionMarkerBackground, 2.0f * dpi);
      draw->AddText({x, y}, color, label);
    }
  };

  draw->PushClipRect(min, max, true);
  const auto a = world(profile->startProjectMetres);
  const auto b = world(profile->endProjectMetres);
  if (const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportSize, a, b)) {
    const auto first = screen((*segment)[0]);
    const auto last = screen((*segment)[1]);
    draw->AddLine(first, last, kSectionMarkerBackground, 4.0f * dpi);
    draw->AddLine(first, last, kSectionIfcColor, 2.0f * dpi);
  }
  marker(a, kSectionIfcColor, "A");
  marker(b, kSectionIfcColor, "B");
  if (ifcSourcesUiState_.siteSectionProbe)
    marker(world(ifcSourcesUiState_.siteSectionProbe->projectMetres), kSectionMarkerColor, "Section point");
  const auto& survey = ifcSourcesUiState_.siteSectionSurvey;
  if (survey && ifcSiteSectionSelectedSample_) {
    if (const auto* selected = FindSectionObservation(*survey, *ifcSiteSectionSelectedSample_)) {
      const auto measured = world(selected->projectMetres);
      const auto* deviation = ifcSiteSectionShowDeviation_ ? SectionDeviation(*survey, selected->sampleIndex) : nullptr;
      if (deviation && deviation->match) {
        const auto tint = SectionDeviationColor(*deviation, survey->deviation->settings.toleranceMetres);
        const auto drawDesign = [&](const util::SurveySurfaceMatch& match, const char* label) {
          const auto design = world(match.surfaceMetres);
          if (const auto line = renderer::ProjectMeasurementSegment(viewProjection, viewportSize, measured, design)) {
            draw->AddLine(screen((*line)[0]), screen((*line)[1]), kSectionMarkerBackground, 4.0f * dpi);
            draw->AddLine(screen((*line)[0]), screen((*line)[1]), tint, 2.0f * dpi);
          }
          marker(design, tint, label, true);
        };
        drawDesign(*deviation->match, deviation->competingMatch ? "Closest IFC candidate" : "Matched IFC surface");
        if (deviation->competingMatch) drawDesign(*deviation->competingMatch, "Competing IFC candidate");
      }
      std::array<char, 32> label{};
      std::snprintf(label.data(), label.size(), "Survey sample %u", selected->sampleIndex);
      marker(measured, kSectionSurveyColor, label.data());
    }
  }
  draw->PopClipRect();
}

void GuiManager::drawIfcSiteMapOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection) const {
  const auto& state = ifcSourcesUiState_;
  const auto& pick = state.siteMap.pick;
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || (!ifcSourcesVisible_ && !ifcSiteMapVisible_) ||
      !state.site || !pick || clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;

  const auto& frame = state.site->frame;
  const auto& [east, north] = pick->selection.eastNorthMetres;
  const auto project = pick->projectMetres ? *pick->projectMetres
      : util::ProjectCoordinates(frame, {east, north, frame.originMetres[2]});
  auto* viewport = ImGui::GetMainViewport();
  const auto point = renderer::ProjectMeasurementPoint(viewProjection,
      glm::dvec2(viewport->Size.x, viewport->Size.y), glm::dvec3(project[0], project[1], project[2]));
  if (!point) return;
  const ImVec2 pixel{viewport->Pos.x + static_cast<float>(point->screenPixels.x),
                     viewport->Pos.y + static_cast<float>(point->screenPixels.y)};
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  if (!ImRect(min, max).Contains(pixel)) return;

  auto* draw = ImGui::GetBackgroundDrawList(viewport);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  draw->PushClipRect(min, max, true);
  draw->AddCircle(pixel, 7.0f * dpi, kSectionMarkerBackground, 0, 4.0f * dpi);
  draw->AddCircle(pixel, 7.0f * dpi, kSectionMarkerColor, 0, 1.8f * dpi);
  if (pick->projectMetres)
    draw->AddCircleFilled(pixel, 2.5f * dpi, kSectionMarkerColor);

  const char* label = pick->projectMetres ? "Map point" : "Map point at site origin height";
  const auto text = ImGui::CalcTextSize(label);
  if (text.x + 8.0f * dpi < clipBounds.size.x) {
    const float x = std::clamp(pixel.x + 12.0f * dpi, min.x + 4.0f * dpi, max.x - text.x - 4.0f * dpi);
    const float y = pixel.y - text.y * 0.5f;
    draw->AddRectFilled({x - 3.0f * dpi, y - dpi}, {x + text.x + 3.0f * dpi, y + text.y + dpi},
                        kSectionMarkerBackground, 2.0f * dpi);
    draw->AddText({x, y}, kSectionMarkerColor, label);
  }
  draw->PopClipRect();
}

void GuiManager::drawIfcSiteLayers(const util::SiteWorkspace &site) {
  const auto &state = ifcSourcesUiState_;
  drawIfcNeuralCaptures(site);
  ImGui::TextWrapped("Register local terrain, imagery, or survey files in the site's projected CRS. "
                     "Reproject data in another CRS before registering it.");
  const auto drawHeightConversion = [&](const util::SiteLayer& layer) {
    if (layer.map || layer.neuralCapture || layer.kind == util::SiteLayerKind::NeuralCapture) return;
    const bool eligible = util::CanDocumentSiteHeightConversion(site.frame, layer);
    if ((!eligible && !layer.heightConversion) || !ImGui::TreeNode("Edit height offset")) return;

    const auto sourceDatum = util::NormalizeSiteReference(layer.verticalReference);
    const auto targetDatum = util::NormalizeSiteReference(site.frame.verticalReference);
    ImGui::TextWrapped("Source datum: %s", sourceDatum.empty() ? "Unknown" : sourceDatum.c_str());
    ImGui::TextWrapped("Site datum: %s", targetDatum.empty() ? "Unknown" : targetDatum.c_str());
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    if (eligible) {
      auto [entry, inserted] = ifcSiteHeightConversionDrafts_.try_emplace(layer.key);
      auto& draft = entry->second;
      if (inserted) {
        draft.applied = layer.heightConversion;
        draft.value = layer.heightConversion.value_or(util::SiteVerticalConversion{});
      }
      SiteNumberInput("Add to layer height (m)", draft.value.offsetMetres);
      ImGui::SetItemTooltip("Add this offset to the source height in metres to reach the current site datum.");
      SiteTextInput("Offset method or evidence", draft.value.method);
      const bool validMethod = HasSiteText(draft.value.method) && draft.value.method.size() <= 4096 &&
          std::ranges::none_of(draft.value.method, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
      const bool finiteOffset = std::isfinite(draft.value.offsetMetres);
      const bool changed = !draft.applied || draft.value != *draft.applied;
      if (!finiteOffset) ImGui::TextWrapped("Enter a finite height offset in metres.");
      if (!validMethod) ImGui::TextWrapped("Enter a concise, single-line offset method or evidence.");
      ImGui::BeginDisabled(!finiteOffset || !validMethod || !changed);
      if (ImGui::Button("Apply offset"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteLayerHeightConversion,
            .sourceKey = layer.key, .siteHeightConversion = draft.value});
      ImGui::EndDisabled();
    } else {
      ImGui::TextWrapped("A documented offset requires two named, different height references. "
                         "The stored offset can be cleared.");
    }
    if (layer.heightConversion) {
      if (eligible) {
        const auto& style = ImGui::GetStyle();
        if (ImGui::GetContentRegionAvail().x >= ImGui::CalcTextSize("Apply offset").x +
            ImGui::CalcTextSize("Clear offset").x + 4.0f * style.FramePadding.x + style.ItemSpacing.x)
          ImGui::SameLine();
      }
      if (ImGui::Button("Clear offset"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteLayerHeightConversion,
            .sourceKey = layer.key, .siteHeightConversion = std::nullopt});
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
  };
  for (size_t index = 0; index < site.layers.size(); ++index) {
    const auto &layer = site.layers[index];
    if (layer.neuralCapture) continue;
    ImGui::PushID(layer.key.c_str());
    std::string label = layer.name.empty() ? util::pathToUtf8(layer.path.filename()) : layer.name;
    if (label.empty()) label = layer.key;
    if (layer.terrain) label = std::string(kTerrainRoleNames[static_cast<size_t>(layer.terrain->role)]) + " / " + label;
    const bool open = ImGui::TreeNodeEx("LayerReference", 0, "%s", label.c_str());
    if (open) {
      ImGui::TextWrapped("%s", util::pathToUtf8(layer.path).c_str());
      if (index < state.siteLayerDiagnostics.size() && !state.siteLayerDiagnostics[index].empty())
        ImGui::TextWrapped("%s", state.siteLayerDiagnostics[index].c_str());
      const auto kindName = layer.kind == util::SiteLayerKind::Geology ? "Geology evidence" :
          layer.kind == util::SiteLayerKind::Vector ? "Vector" : kSiteLayerNames[static_cast<size_t>(layer.kind)];
      ImGui::TextWrapped("%s: %s", kindName, layer.horizontalReference.c_str());
      ImGui::TextWrapped("Axis order: %s", kSiteAxisLabels[static_cast<size_t>(layer.axisOrder)]);
      ImGui::TextWrapped("Scale: %.12g metres per unit", layer.metresPerUnit);
      ImGui::TextWrapped("Vertical reference: %s", layer.verticalReference.empty() ? "Unknown" : layer.verticalReference.c_str());
      if (layer.heightConversion)
        ImGui::TextWrapped("Height offset to site: %+.12g m (%s)",
            layer.heightConversion->offsetMetres, layer.heightConversion->method.c_str());
      drawHeightConversion(layer);
      if (layer.kind == util::SiteLayerKind::Terrain) drawIfcTerrainLayer(layer);
      if (!layer.fingerprint.digest.empty() && ImGui::TreeNode("Source fingerprint and placement")) {
        ImGui::TextWrapped("SHA-256: %s", layer.fingerprint.digest.c_str());
        ImGui::TextWrapped("Transform from layer coordinates to project XYZ (m)");
        const auto &matrix = layer.projectFromSource;
        for (size_t row = 0; row < 3; ++row)
          ImGui::TextWrapped("%s: %.12g, %.12g, %.12g, %.12g", kProjectAxes[row],
              matrix[row], matrix[4 + row], matrix[8 + row], matrix[12 + row]);
        ImGui::TreePop();
      }
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      if (ImGui::SmallButton("Remove layer"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteLayer, .sourceKey = layer.key});
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
    ImGui::PopID();
  }

  if (site.layers.size() >= util::kMaxSiteLayers || !ImGui::TreeNodeEx("Register layer", site.layers.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    return;
  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  auto &draft = ifcSiteLayerDraft_;
  if (SiteTextInput("Local file path", ifcSiteLayerPath_)) ifcTerrainPickerError_.clear();
  SiteTextInput("Layer name (optional)", draft.name);
  ImGui::TextUnformatted("Layer kind");
  int kind = static_cast<int>(draft.kind);
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::Combo("##LayerKind", &kind, kSiteLayerNames.data(), static_cast<int>(kSiteLayerNames.size())))
    draft.kind = static_cast<util::SiteLayerKind>(kind);
  const bool terrain = draft.kind == util::SiteLayerKind::Terrain;
  if (terrain) {
    if (ImGui::Button("Browse GeoTIFF...")) {
      try {
        auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
        if (const auto path = PickNativeTerrainPath(owner)) {
          ifcSiteLayerPath_ = util::pathToUtf8(*path);
          ifcTerrainPickerError_.clear();
        }
      } catch (const std::exception &error) {
        ifcTerrainPickerError_ = error.what();
      }
    }
    if (!ifcTerrainPickerError_.empty()) ImGui::TextWrapped("%s", ifcTerrainPickerError_.c_str());
    if (!ifcSiteLayerPath_.empty() && !IsTerrainPath(ifcSiteLayerPath_))
      ImGui::TextWrapped("Choose a local .tif or .tiff elevation file.");
    if (!draft.terrain) draft.terrain.emplace();
    EditTerrainSettings(*draft.terrain);
  }
  SiteTextInput("Layer horizontal CRS", draft.horizontalReference);
  SiteTextInput("Layer vertical reference (empty if unknown)", draft.verticalReference);
  if (terrain) {
    ImGui::TextWrapped("GeoTIFF coordinate order: easting, northing, elevation");
    SiteNumberInput("Metres per horizontal map unit", draft.metresPerUnit);
  } else {
    ImGui::TextUnformatted("Source coordinate order");
    int axisOrder = static_cast<int>(draft.axisOrder);
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("##AxisOrder", &axisOrder, kSiteAxisLabels.data(), static_cast<int>(kSiteAxisLabels.size())))
      draft.axisOrder = static_cast<util::SiteAxisOrder>(axisOrder);
    SiteNumberInput("Metres per layer unit", draft.metresPerUnit);
  }

  const bool knownVerticalReferences = HasSiteText(site.frame.verticalReference) && HasSiteText(draft.verticalReference);
  const bool compatibleHeight = util::CompatibleSiteHeights(site.frame.verticalReference, draft.verticalReference);
  const bool canConvertHeight = knownVerticalReferences && !compatibleHeight;
  if (canConvertHeight) {
    bool convert = draft.heightConversion.has_value();
    if (ImGui::Checkbox("Document a height offset", &convert)) {
      if (convert) draft.heightConversion.emplace();
      else draft.heightConversion.reset();
    }
    if (auto &conversion = draft.heightConversion) {
      SiteNumberInput("Add to layer height (m)", conversion->offsetMetres);
      SiteTextInput("Offset method or evidence", conversion->method);
    }
  }
  if (!compatibleHeight && !(canConvertHeight && draft.heightConversion))
    ImGui::TextWrapped("Height comparisons are unavailable with these references.");

  const bool matchingCrs = HasSiteText(draft.horizontalReference) &&
      util::NormalizeSiteReference(draft.horizontalReference) == util::NormalizeSiteReference(site.frame.horizontalReference);
  if (HasSiteText(draft.horizontalReference) && !matchingCrs)
    ImGui::TextWrapped("Use a file in the site CRS or reproject it first.");
  const bool validConversion = !canConvertHeight || !draft.heightConversion ||
      (std::isfinite(draft.heightConversion->offsetMetres) && HasSiteText(draft.heightConversion->method));
  const bool rasterInputValid = !terrain || (IsTerrainPath(ifcSiteLayerPath_) && ValidTerrainSettings(*draft.terrain));
  const bool canRegister = matchingCrs && HasSiteText(ifcSiteLayerPath_) &&
      draft.metresPerUnit > 0.0 && std::isfinite(draft.metresPerUnit) && validConversion && rasterInputValid;
  ImGui::BeginDisabled(!canRegister);
  if (ImGui::Button("Register layer")) {
    auto layer = draft;
    if (!canConvertHeight) layer.heightConversion.reset();
    if (terrain) layer.axisOrder = util::SiteAxisOrder::EastingNorthingHeight;
    else layer.terrain.reset();
    queueIfcSourcesRequest({.command = IfcSourcesCommand::AddSiteLayer, .path = ifcSiteLayerPath_, .siteLayer = std::move(layer)});
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  ImGui::TreePop();
}

void GuiManager::drawIfcNeuralCaptures(const util::SiteWorkspace& site) {
  const auto& state = ifcSourcesUiState_;
  const auto hasCapture = std::ranges::any_of(site.layers, [](const auto& layer) { return layer.neuralCapture.has_value(); });
  if (!ImGui::TreeNodeEx("Neural site captures", hasCapture ? ImGuiTreeNodeFlags_DefaultOpen : 0)) return;
  const bool busy = state.busy || ifcSourcesRequest_.has_value();
  if (!state.neuralRenderDiagnostic.empty()) ImGui::TextWrapped("%s", state.neuralRenderDiagnostic.c_str());
  if (!state.neuralCameraName.empty()) {
    ImGui::TextWrapped("Calibrated camera %s", state.neuralCameraName.c_str());
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Return to editor camera"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::ExitNeuralCamera});
    ImGui::EndDisabled();
  }

  const auto sameLineIfFits = [](const char* label) {
    const auto& style = ImGui::GetStyle();
    const float width = ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
      ImGui::SameLine();
  };
  const auto drawRms = [](const char* label, const util::NeuralCaptureResidualTotals& totals) {
    if (totals.count == 0) {
      ImGui::TextDisabled("%s: none", label);
      return;
    }
    if (totals.horizontalRmsMetres)
      ImGui::TextWrapped("%s (%zu): horizontal RMS %.4g m", label, totals.count, *totals.horizontalRmsMetres);
    if (totals.verticalRmsMetres)
      ImGui::TextWrapped("Vertical RMS %.4g m", *totals.verticalRmsMetres);
  };
  for (size_t index = 0; index < site.layers.size(); ++index) {
    const auto& layer = site.layers[index];
    if (!layer.neuralCapture) continue;
    const auto& capture = *layer.neuralCapture;
    const auto row = std::ranges::find(state.neuralCaptures, layer.key, &IfcNeuralCaptureUi::key);
    const bool renderable = row != state.neuralCaptures.end() && row->canFrame;
    const bool fieldLoaded = row != state.neuralCaptures.end() && row->radianceField;
    const bool relightable = row != state.neuralCaptures.end() && row->relightable;
    ImGui::PushID(layer.key.c_str());
    if (ImGui::TreeNodeEx("Capture", 0, "%s", layer.name.c_str())) {
      const auto* kind = capture.representation == util::NeuralCaptureRepresentation::GaussianSplats
          ? (relightable ? "Relightable Gaussian splats" : "Gaussian splats")
          : capture.representation == util::NeuralCaptureRepresentation::GaussianTiles
          ? "Streamed Gaussian tiles" : fieldLoaded ? "Neural radiance field" : "NeRF pose reference";
      ImGui::Text("%s", kind);
      if (row != state.neuralCaptures.end() && !row->tileStatus.empty()) {
        ImGui::TextWrapped("%s", row->tileStatus.c_str());
        ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
        if (ImGui::Button("Retry failed tiles"))
          queueIfcSourcesRequest({.command = IfcSourcesCommand::RetryGaussianTiles, .sourceKey = layer.key});
        ImGui::EndDisabled();
      }
      ImGui::TextWrapped("%s", util::pathToUtf8(layer.path).c_str());
      if (index < state.siteLayerDiagnostics.size() && !state.siteLayerDiagnostics[index].empty())
        ImGui::TextWrapped("%s", state.siteLayerDiagnostics[index].c_str());
      ImGui::TextWrapped("Survey CRS %s (%s)", layer.horizontalReference.c_str(),
          kSiteAxisLabels[static_cast<size_t>(layer.axisOrder)]);
      ImGui::TextWrapped("Height reference: %s", layer.verticalReference.empty() ? "Unknown" : layer.verticalReference.c_str());
      ImGui::TextWrapped("Capture %s (%s), %zu calibrated cameras", capture.provenance.captureId.c_str(),
          capture.provenance.method.c_str(), capture.cameras.size());
      if (row != state.neuralCaptures.end() && row->fit) {
        const auto& fit = *row->fit;
        ImGui::TextWrapped("%s, %.12g m per source unit (%s)",
            capture.surveyTransform ? "Supplied survey transform" : "Fitted similarity", fit.scaleMetresPerUnit,
            capture.sourceUnits.c_str());
        if (!fit.verticalDiagnostic.empty()) ImGui::TextWrapped("%s", fit.verticalDiagnostic.c_str());
        if (!fit.geometryDiagnostic.empty()) ImGui::TextWrapped("%s", fit.geometryDiagnostic.c_str());
        drawRms(capture.surveyTransform ? "Registration observations" : "Fit controls", fit.fit);
        drawRms("Withheld checks", fit.check);
        if (!fit.residuals.empty() && ImGui::TreeNode("Control point residuals")) {
          if (ImGui::BeginTable("Control residuals", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableSetupColumn("Point");
            ImGui::TableSetupColumn("Horizontal (m)");
            ImGui::TableSetupColumn("Vertical (m)");
            ImGui::TableHeadersRow();
            for (size_t control = 0; control < fit.residuals.size(); ++control) {
              const auto& residual = fit.residuals[control];
              ImGui::TableNextRow();
              ImGui::TableNextColumn();
              ImGui::Text("%s %zu", capture.controls[control].checkOnly ? "Check" :
                  capture.surveyTransform ? "Observation" : "Fit", control + 1);
              ImGui::TableNextColumn();
              ImGui::Text("%.5g", residual.horizontalMetres);
              ImGui::TableNextColumn();
              if (residual.verticalMetres) ImGui::Text("%+.5g", *residual.verticalMetres);
              else ImGui::TextDisabled("Unavailable");
            }
            ImGui::EndTable();
          }
          ImGui::TreePop();
        }
      }
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      ImGui::BeginDisabled(!renderable);
      bool visible = capture.visible;
      if (ImGui::Checkbox("Visible in raster views", &visible))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::SetNeuralCaptureVisibility, .sourceKey = layer.key,
                                .visible = visible});
      ImGui::BeginDisabled(!visible);
      if (ImGui::Button("Frame capture"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::FrameNeuralCapture, .sourceKey = layer.key});
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      sameLineIfFits("Remove capture");
      if (ImGui::Button("Remove capture"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteLayer, .sourceKey = layer.key});
      ImGui::EndDisabled();
      const bool supportsExclusions = capture.representation != util::NeuralCaptureRepresentation::NeRF ||
          fieldLoaded || !capture.exclusionRegions.empty();
      if (supportsExclusions && ImGui::TreeNodeEx("Capture exclusion regions", 0,
          "Capture exclusion regions (%zu)", capture.exclusionRegions.size())) {
        ImGui::TextWrapped("Hide this capture inside boxes defined in project XYZ metres. Y is height.");
        auto& draft = ifcNeuralExclusionDrafts_.try_emplace(layer.key, capture.exclusionRegions).first->second;
        ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
        std::optional<size_t> removeRegion;
        for (size_t regionIndex = 0; regionIndex < draft.size(); ++regionIndex) {
          ImGui::PushID(static_cast<int>(regionIndex));
          if (ImGui::TreeNodeEx("Box", ImGuiTreeNodeFlags_DefaultOpen, "Box %zu", regionIndex + 1)) {
            auto& box = draft[regionIndex];
            ImGui::TextUnformatted("Minimum XYZ");
            EditIfcVector("Minimum", box.boundsMinMetres);
            ImGui::TextUnformatted("Maximum XYZ");
            EditIfcVector("Maximum", box.boundsMaxMetres);
            if (ImGui::SmallButton("Remove box")) removeRegion = regionIndex;
            ImGui::TreePop();
          }
          ImGui::PopID();
        }
        if (removeRegion)
          draft.erase(draft.begin() + static_cast<std::ptrdiff_t>(*removeRegion));
        ImGui::BeginDisabled(draft.size() >= util::kMaxSiteNeuralCaptureExclusionRegions);
        if (ImGui::Button("Add exclusion box")) {
          const auto center = state.pickedProjectMetres.value_or(util::SitePoint{});
          auto low = center;
          auto high = center;
          for (size_t axis = 0; axis < center.size(); ++axis) {
            low[axis] -= 0.5;
            high[axis] += 0.5;
          }
          draft.push_back({low, high});
        }
        ImGui::SetItemTooltip("Start with a one-metre box centered on the last picked IFC point, or on the project origin.");
        ImGui::EndDisabled();
        const bool valid = std::ranges::all_of(draft, util::IsValidSiteNeuralCaptureExclusionRegion);
        if (!valid)
          ImGui::TextWrapped("Enter finite bounds with the minimum below the maximum on all three axes.");
        const bool edited = draft != capture.exclusionRegions;
        ImGui::BeginDisabled(!edited || !valid);
        if (ImGui::Button("Apply exclusion regions"))
          queueIfcSourcesRequest({.command = IfcSourcesCommand::SetNeuralCaptureExclusionRegions,
              .sourceKey = layer.key, .neuralCaptureExclusionRegions = draft});
        ImGui::EndDisabled();
        sameLineIfFits("Revert edits");
        ImGui::BeginDisabled(!edited);
        if (ImGui::Button("Revert edits")) draft = capture.exclusionRegions;
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::TreePop();
      }
      if (fieldLoaded) {
        ImGui::BeginDisabled(busy || !renderable);
        if (ImGui::TreeNode("Preview placement")) {
          auto& draft = ifcRadiancePlacementDrafts_.try_emplace(layer.key, capture.placement).first->second;
          EditIfcVector("Translation (m)", draft.translationMetres);
          EditIfcVector("Rotation (degrees)", draft.rotationDegrees);
          SiteNumberInput("Uniform scale", draft.scale);
          const bool valid = FiniteSitePoint(draft.translationMetres) && FiniteSitePoint(draft.rotationDegrees) &&
              std::isfinite(draft.scale) && draft.scale > 0;
          ImGui::BeginDisabled(!valid || draft == capture.placement);
          if (ImGui::Button("Apply preview placement"))
            queueIfcSourcesRequest({.command = IfcSourcesCommand::SetRadianceFieldPlacement,
                .sourceKey = layer.key, .radiancePlacement = draft});
          ImGui::EndDisabled();
          sameLineIfFits("Restore surveyed placement");
          if (ImGui::Button("Restore surveyed placement")) {
            draft = {};
            if (draft != capture.placement)
              queueIfcSourcesRequest({.command = IfcSourcesCommand::SetRadianceFieldPlacement,
                  .sourceKey = layer.key, .radiancePlacement = draft});
          }
          ImGui::TreePop();
        }
        ImGui::EndDisabled();
      }
      if (!capture.cameras.empty()) {
        ImGui::BeginDisabled(busy || !renderable || !capture.visible);
        if (ImGui::BeginCombo("Calibrated cameras",
            state.neuralCameraLayer == layer.key ? state.neuralCameraName.c_str() : "Select camera")) {
          for (const auto& camera : capture.cameras) {
            if (ImGui::Selectable(camera.id.c_str(),
                state.neuralCameraLayer == layer.key && state.neuralCameraName == camera.id))
              queueIfcSourcesRequest({.command = IfcSourcesCommand::PreviewNeuralCamera,
                  .sourceKey = layer.key, .name = camera.id});
          }
          ImGui::EndCombo();
        }
        ImGui::EndDisabled();
      }
      ImGui::TreePop();
    }
    ImGui::PopID();
  }
  if (site.layers.size() < util::kMaxSiteLayers) {
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    if (SiteTextInput("Surveyed capture manifest", ifcNeuralCapturePath_)) ifcNeuralCapturePickerError_.clear();
    if (ImGui::Button("Browse manifests...")) {
      try {
        auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
        if (const auto path = PickNativeNeuralCapturePath(owner)) {
          ifcNeuralCapturePath_ = util::pathToUtf8(*path);
          ifcNeuralCapturePickerError_.clear();
        }
      } catch (const std::exception& error) {
        ifcNeuralCapturePickerError_ = error.what();
      }
    }
    sameLineIfFits("Register neural capture");
    ImGui::BeginDisabled(!HasSiteText(ifcNeuralCapturePath_));
    if (ImGui::Button("Register neural capture"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::RegisterNeuralCapture, .path = ifcNeuralCapturePath_});
    ImGui::EndDisabled();
    if (!ifcNeuralCapturePickerError_.empty()) ImGui::TextWrapped("%s", ifcNeuralCapturePickerError_.c_str());
    ImGui::EndDisabled();
  }
  ImGui::TreePop();
}

void GuiManager::drawIfcTerrainLayer(const util::SiteLayer &layer) {
  const auto &state = ifcSourcesUiState_;
  const auto stats = std::ranges::find(state.terrainLayers, layer.key, &IfcTerrainLayerUiState::key);
  if (stats != state.terrainLayers.end()) {
    if (!stats->status.empty()) ImGui::TextWrapped("Terrain: %s", stats->status.c_str());
    if (!stats->diagnostic.empty()) ImGui::TextWrapped("%s", stats->diagnostic.c_str());
  }

  if (const auto &terrain = layer.terrain) {
    const auto &window = terrain->window;
    ImGui::TextWrapped("Window: col %u, row %u, %u × %u samples", window.x, window.y, window.width, window.height);
    if (terrain->metresPerElevationUnit)
      ImGui::TextWrapped("Elevation scale: %.12g metres per source unit", *terrain->metresPerElevationUnit);
    if (const auto &raster = terrain->raster;
        raster && ImGui::TreeNode("GeoTIFF metadata")) {
      ImGui::TextWrapped("Raster: %u × %u samples, tiles %u × %u",
          raster->width, raster->height, raster->tileWidth, raster->tileHeight);
      ImGui::TextWrapped("%s. Coordinates and samples use pixel centers.",
          raster->pixelIsPoint ? "PixelIsPoint" : "PixelIsArea");
      if (raster->noData) ImGui::TextWrapped("Source NoData value: %.12g", *raster->noData);
      else if (raster->hasNoData) ImGui::TextUnformatted("Source NoData mask is present.");
      else ImGui::TextUnformatted("No NoData value declared.");
      const auto &transform = raster->projectedFromSample;
      ImGui::TextWrapped("Pixel-center affine (map units, origin / column / row)");
      ImGui::TextWrapped("E: %.12g, %.12g, %.12g", transform[0], transform[1], transform[2]);
      ImGui::TextWrapped("N: %.12g, %.12g, %.12g", transform[3], transform[4], transform[5]);
      ImGui::TreePop();
    }
  }
  const bool sampled = stats != state.terrainLayers.end() && stats->totalSamples != 0u;
  if (sampled) {
    ImGui::TextWrapped("Resolution: %.9g m / column, %.9g m / row",
        stats->columnResolutionMetres, stats->rowResolutionMetres);
    ImGui::TextWrapped("Valid samples: %llu / %llu",
        static_cast<unsigned long long>(stats->validSamples), static_cast<unsigned long long>(stats->totalSamples));
    ImGui::TextWrapped("Tiles decoded: %llu   Cache hits: %llu",
        static_cast<unsigned long long>(stats->tilesRead), static_cast<unsigned long long>(stats->cacheHits));
    constexpr double bytesPerMiB = 1024.0 * 1024.0;
    ImGui::TextWrapped("Peak raster working memory: %.3f MiB", static_cast<double>(stats->peakWorkingBytes) / bytesPerMiB);
    if (stats->displayDetail == 0u) ImGui::TextUnformatted("Display LOD: full resolution");
    else ImGui::TextWrapped("Display LOD: %u", stats->displayDetail);
  }

  auto draft = std::ranges::find(ifcTerrainLayerDrafts_, layer.key, &IfcTerrainLayerDraft::key);
  if (draft == ifcTerrainLayerDrafts_.end()) {
    ifcTerrainLayerDrafts_.push_back({.key = layer.key,
        .applied = layer.terrain, .settings = layer.terrain.value_or(util::SiteTerrainSettings{})});
    draft = std::prev(ifcTerrainLayerDrafts_.end());
  }
  if (draft->applied.has_value() != layer.terrain.has_value() ||
      (draft->applied && !SameTerrainOptions(*draft->applied, *layer.terrain))) {
    draft->applied = layer.terrain;
    draft->settings = layer.terrain.value_or(util::SiteTerrainSettings{});
  }

  const bool hasTerrain = layer.terrain.has_value();
  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  if (hasTerrain) {
    bool visible = layer.terrain->visible;
    if (ImGui::Checkbox("Show terrain", &visible)) {
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetTerrainVisibility, .sourceKey = layer.key, .visible = visible});
    }
  }
  if (ImGui::TreeNodeEx("Raster settings", hasTerrain ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
    EditTerrainSettings(draft->settings);
    const bool geoTiff = IsTerrainPath(util::pathToUtf8(layer.path));
    if (!geoTiff) ImGui::TextWrapped("A local .tif or .tiff elevation file is required to load a raster window.");
    bool withinRaster = true;
    if (hasTerrain && layer.terrain->raster && draft->settings.window.width != 0u) {
      const auto &window = draft->settings.window;
      const auto &raster = *layer.terrain->raster;
      withinRaster = uint64_t(window.x) + window.width <= raster.width &&
          uint64_t(window.y) + window.height <= raster.height;
      if (!withinRaster) ImGui::TextWrapped("The window extends beyond the source raster.");
    }
    ImGui::BeginDisabled(!geoTiff || !withinRaster || !ValidTerrainSettings(draft->settings));
    if (ImGui::Button(hasTerrain ? "Update raster window" : "Load raster window")) {
      auto settings = draft->settings;
      settings.visible = !hasTerrain || layer.terrain->visible;
      settings.raster.reset();
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetTerrainWindow, .sourceKey = layer.key,
                             .terrainSettings = std::move(settings)});
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  if (sampled && ImGui::TreeNode("Export elevation samples")) {
    ImGui::TextWrapped("Export cell-center samples and validity at the loaded window's native resolution.");
    SiteTextInput("CSV destination", draft->exportPath);
    ImGui::BeginDisabled(!HasSourceExtension(draft->exportPath, ".csv"));
    if (ImGui::Button("Export terrain samples"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::ExportTerrainSamples, .sourceKey = layer.key, .path = draft->exportPath});
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  ImGui::EndDisabled();
}

void GuiManager::drawIfcTerrainPick() {
  const auto &state = ifcSourcesUiState_;
  if (!state.terrainPick) return;
  const auto &pick = *state.terrainPick;
  const auto layer = std::ranges::find(state.site->layers, pick.key, &util::SiteLayer::key);
  if (layer == state.site->layers.end() || !layer->terrain || !layer->terrain->visible) return;
  ImGui::SeparatorText("Terrain pick");
  ImGui::TextWrapped("%s", pick.name.c_str());
  ImGui::TextWrapped("Project XYZ (m, +Y up): %.12g, %.12g, %.12g",
      pick.projectMetres[0], pick.projectMetres[1], pick.projectMetres[2]);
  ImGui::TextWrapped("Site easting: %.12g m", pick.siteMetres[0]);
  ImGui::TextWrapped("Site northing: %.12g m", pick.siteMetres[1]);
  ImGui::TextWrapped("Elevation: %.12g source units", pick.rawElevation);
  ImGui::SetItemTooltip("Terrain picks use the native sample window and valid cells.");
  if (pick.heightVerified)
    ImGui::TextWrapped("Site height: %.12g m (%s)", pick.siteMetres[2], state.site->frame.verticalReference.c_str());
  else
    ImGui::TextWrapped("Site height unavailable. The terrain height datum is unverified.");
}

void GuiManager::drawIfcSiteChecks(const util::SiteWorkspace &site) {
  const auto &state = ifcSourcesUiState_;
  for (size_t index = 0; index < site.checks.size(); ++index) {
    const auto &check = site.checks[index];
    ImGui::PushID(static_cast<int>(index));
    if (ImGui::TreeNodeEx("SavedControlCheck", 0, "%s", check.name.c_str())) {
      const auto layer = std::ranges::find(site.layers, check.layerKey, &util::SiteLayer::key);
      if (layer != site.layers.end())
        ImGui::TextWrapped("Layer: %s", layer->name.c_str());
      if (index < state.siteCheckResiduals.size() && state.siteCheckResiduals[index]) {
        const auto &residual = *state.siteCheckResiduals[index];
        ImGui::TextWrapped("Horizontal residual: %.9g m", residual.horizontalMetres);
        ImGui::TextWrapped("Layer minus project: E %+.9g m, N %+.9g m",
            residual.deltaEastMetres, residual.deltaNorthMetres);
        if (residual.verticalMetres)
          ImGui::TextWrapped("Vertical residual (layer minus project): %+.9g m", *residual.verticalMetres);
        else
          ImGui::TextWrapped("Vertical residual unavailable. %s", residual.verticalDiagnostic.c_str());
      } else {
        ImGui::TextWrapped("Stale control check. Its layer or IFC witness could not be verified.");
      }
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      if (ImGui::SmallButton("Remove control check"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteCheck, .siteCheckIndex = index});
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
    ImGui::PopID();
  }

  if (site.layers.empty()) {
    ImGui::TextWrapped("Register a layer to compare a project point with a surveyed point.");
    return;
  }
  const auto canCompareLayer = [](const auto& layer) {
    return layer.kind != util::SiteLayerKind::Geology && !layer.neuralCapture;
  };
  const auto firstCheckLayer = std::ranges::find_if(site.layers, canCompareLayer);
  if (firstCheckLayer == site.layers.end()) {
    ImGui::TextWrapped("Register a terrain, imagery, survey, or vector layer to create a control check.");
    return;
  }
  if (site.checks.size() >= util::kMaxSiteChecks || !ImGui::TreeNodeEx("New control check", site.checks.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    return;
  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  auto layer = std::ranges::find(site.layers, ifcSiteCheckLayerKey_, &util::SiteLayer::key);
  if (layer == site.layers.end() || !canCompareLayer(*layer)) {
    layer = firstCheckLayer;
    ifcSiteCheckLayerKey_ = layer->key;
  }
  ImGui::TextUnformatted("Source layer");
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::BeginCombo("##CheckLayer", layer->name.c_str())) {
    for (auto entry = site.layers.begin(); entry != site.layers.end(); ++entry) {
      if (!canCompareLayer(*entry)) continue;
      ImGui::PushID(entry->key.c_str());
      if (ImGui::Selectable(entry->name.c_str(), entry == layer)) {
        layer = entry;
        ifcSiteCheckLayerKey_ = entry->key;
      }
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  const auto layerIndex = static_cast<size_t>(layer - site.layers.begin());
  const bool usableLayer = layerIndex >= state.siteLayerDiagnostics.size() || state.siteLayerDiagnostics[layerIndex].empty();
  if (!usableLayer) ImGui::TextWrapped("%s", state.siteLayerDiagnostics[layerIndex].c_str());

  auto &draft = ifcSiteCheckDraft_;
  SiteTextInput("Control check name", draft.name);
  ImGui::BeginDisabled(!state.pickedProjectMetres && !ifcSiteCheckUsePick_);
  ImGui::Checkbox("Use BIM pick", &ifcSiteCheckUsePick_);
  ImGui::EndDisabled();
  if (ifcSiteCheckUsePick_ && !state.pickedProjectMetres)
    ImGui::TextWrapped("Pick an IFC point in the viewport.");
  const auto &project = ifcSiteCheckUsePick_ && state.pickedProjectMetres ? *state.pickedProjectMetres : draft.projectMetres;
  if (ifcSiteCheckUsePick_) {
    if (state.pickedProjectMetres)
      ImGui::TextWrapped("Picked project XYZ (m): %.12g, %.12g, %.12g", project[0], project[1], project[2]);
  } else {
    ImGui::TextUnformatted("Project XYZ (m, +Y up)");
    EditIfcVector("Project check point", draft.projectMetres);
  }
  if (layer->terrain)
    ImGui::TextWrapped("Observation (east and north in map units, height in elevation units)");
  else
    ImGui::TextWrapped("Observation in layer units (%s)", kSiteAxisLabels[static_cast<size_t>(layer->axisOrder)]);
  EditIfcVector("Layer check point", draft.layerCoordinates,
      layer->axisOrder == util::SiteAxisOrder::EastingNorthingHeight ? kSiteAxes : kNorthFirstAxes);
  const bool valid = usableLayer && HasSiteText(draft.name) && FiniteSitePoint(project) && FiniteSitePoint(draft.layerCoordinates) &&
      (!ifcSiteCheckUsePick_ || state.pickedProjectMetres.has_value());
  ImGui::BeginDisabled(!valid);
  if (ImGui::Button("Save control check")) {
    auto check = draft;
    check.projectMetres = project;
    check.layerKey = layer->key;
    queueIfcSourcesRequest({.command = IfcSourcesCommand::SaveSiteCheck, .siteCheck = std::move(check), .useSitePick = ifcSiteCheckUsePick_});
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  ImGui::TreePop();
}

} // namespace container::ui
