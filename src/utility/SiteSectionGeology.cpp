#include "Container/utility/SiteSectionGeology.h"

#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace container::util {
namespace {

constexpr double kSectionPrecisionMetres = 1e-8;
using ChartPoint = std::array<double, 2>;

struct SectionPosition {
  ChartPoint chart; // Station and site elevation.
  double lateralOffsetMetres{};
};

struct SectionProjector {
  std::array<double, 2> start;
  double scale{}, east{}, north{}, squaredLength{}, lengthMetres{};

  explicit SectionProjector(const SiteSection& section) : start(section.startEastNorthMetres) {
    const double dx = section.endEastNorthMetres[0] - start[0];
    const double dy = section.endEastNorthMetres[1] - start[1];
    lengthMetres = std::hypot(dx, dy);
    if (!std::isfinite(lengthMetres) || lengthMetres < 1e-6)
      throw std::invalid_argument("Geology section requires distinct endpoints and a finite length.");
    scale = (std::max)(std::abs(dx), std::abs(dy));
    east = dx / scale;
    north = dy / scale;
    squaredLength = std::fma(east, east, north * north);
  }

  [[nodiscard]] SectionPosition project(const SitePoint& enh, double heightOffsetMetres) const {
    const double easting = enh[0] - start[0], northing = enh[1] - start[1];
    const double fraction = std::fma(east, easting / scale, north * (northing / scale)) / squaredLength;
    double station = fraction * lengthMetres;
    double lateral = std::fma(east, northing, -north * easting) / std::sqrt(squaredLength);
    const double elevation = enh[2] + heightOffsetMetres;
    if (!std::isfinite(station) || !std::isfinite(lateral) || !std::isfinite(elevation))
      throw std::invalid_argument("Geology coordinates exceed the finite section range.");
    if (std::abs(station) <= kSectionPrecisionMetres) station = 0.0;
    else if (std::abs(station - lengthMetres) <= kSectionPrecisionMetres) station = lengthMetres;
    if (std::abs(lateral) <= kSectionPrecisionMetres) lateral = 0.0;
    return {{station, elevation}, lateral};
  }
};

[[nodiscard]] std::optional<double> HeightOffset(const SiteSectionGeologyInput& input,
                                                  const SiteFrame& frame) {
  if (input.heightConversion) {
    if (!std::isfinite(input.heightConversion->offsetMetres) || input.heightConversion->method.empty())
      throw std::invalid_argument("A geology height conversion requires a finite offset and a documented method.");
    if (!NormalizeSiteReference(frame.verticalReference).empty() &&
        !NormalizeSiteReference(input.source->verticalReference).empty())
      return input.heightConversion->offsetMetres;
  }
  if (CompatibleSiteHeights(frame.verticalReference, input.source->verticalReference)) return 0.0;
  return std::nullopt;
}

void AddLogInterval(SiteSectionGeologyBorehole& log, std::optional<size_t> intervalIndex,
                    double from, double to, size_t& intervalCount) {
  if (to <= from) return;
  if (intervalCount == kMaxSiteSectionGeologyIntervals)
    throw std::invalid_argument("The section contains too many geology intervals. Narrow the corridor or section.");
  const double fromElevation = log.collarElevationMetres - from;
  const double toElevation = log.collarElevationMetres - to;
  if (!std::isfinite(fromElevation) || !std::isfinite(toElevation))
    throw std::invalid_argument("Borehole elevations exceed the finite section range.");
  log.intervals.push_back({intervalIndex, from, to, fromElevation, toElevation});
  ++intervalCount;
}

void ProjectBoreholes(SiteSectionGeologyDataset& output, const SectionProjector& projector,
                      double halfWidthMetres, double heightOffsetMetres, size_t& intervalCount,
                      std::stop_token stop) {
  const auto& boreholes = output.input.source->boreholes;
  for (size_t holeIndex = 0; holeIndex < boreholes.size(); ++holeIndex) {
    checkModelImportCancellation(stop);
    const auto& hole = boreholes[holeIndex];
    if (!hole.vertical) continue;
    const auto collar = projector.project(hole.collarMetres, heightOffsetMetres);
    if (collar.chart[0] < 0.0 || collar.chart[0] > projector.lengthMetres ||
        std::abs(collar.lateralOffsetMetres) - halfWidthMetres > kSectionPrecisionMetres)
      continue;
    SiteSectionGeologyBorehole log{.boreholeIndex = holeIndex, .stationMetres = collar.chart[0],
        .lateralOffsetMetres = collar.lateralOffsetMetres, .collarElevationMetres = collar.chart[1]};
    double cursor = 0.0;
    for (size_t intervalIndex = 0; intervalIndex < hole.intervals.size(); ++intervalIndex) {
      if ((intervalIndex & 255u) == 0) checkModelImportCancellation(stop);
      const auto& interval = hole.intervals[intervalIndex];
      AddLogInterval(log, std::nullopt, cursor, interval.fromDepthMetres, intervalCount);
      AddLogInterval(log, intervalIndex, interval.fromDepthMetres, interval.toDepthMetres, intervalCount);
      cursor = interval.toDepthMetres;
    }
    AddLogInterval(log, std::nullopt, cursor, hole.loggedDepthMetres, intervalCount);
    output.boreholes.push_back(std::move(log));
  }
  std::ranges::sort(output.boreholes, [](const auto& a, const auto& b) {
    return std::tie(a.stationMetres, a.lateralOffsetMetres, a.boreholeIndex) <
           std::tie(b.stationMetres, b.lateralOffsetMetres, b.boreholeIndex);
  });
}

void ClipSegment(std::vector<SiteSectionGeologySegment>& segments, ChartPoint a, ChartPoint b,
                 double lengthMetres, size_t triangleIndex) {
  if (b < a) std::swap(a, b);
  if (a[0] > lengthMetres || b[0] < 0.0 || a == b) return;
  const auto heightAt = [&](double station) {
    return std::lerp(a[1], b[1], (station - a[0]) / (b[0] - a[0]));
  };
  // A vertical trace within either edge of the finite section has positive
  // extent in elevation. A tangent point has no line to present.
  const ChartPoint first = a[0] < 0.0 ? ChartPoint{0.0, heightAt(0.0)} : a;
  const ChartPoint last = b[0] > lengthMetres ? ChartPoint{lengthMetres, heightAt(lengthMetres)} : b;
  if (first == last) return;
  segments.push_back({triangleIndex, first[0], last[0], first[1], last[1]});
}

struct PlaneEdge {
  size_t triangleIndex{std::numeric_limits<size_t>::max()};
  bool coplanarLeft{}, coplanarRight{}, crossesPlane{};
};

using PlaneEdges = std::map<std::pair<ChartPoint, ChartPoint>, PlaneEdge>;

void RecordPlaneEdge(PlaneEdges& edges, ChartPoint a, ChartPoint b, const ChartPoint* coplanarThird,
                     size_t triangleIndex) {
  if (a == b) return;
  if (b < a) std::swap(a, b);
  auto& edge = edges[{a, b}];
  edge.triangleIndex = (std::min)(edge.triangleIndex, triangleIndex);
  if (!coplanarThird) {
    edge.crossesPlane = true;
    return;
  }
  const double cross = (b[0] - a[0]) * ((*coplanarThird)[1] - a[1]) -
                       (b[1] - a[1]) * ((*coplanarThird)[0] - a[0]);
  edge.coplanarLeft |= cross > 0.0;
  edge.coplanarRight |= cross < 0.0;
}

ChartPoint InterpolateCrossing(const SectionPosition& a, const SectionPosition& b) {
  const double t = a.lateralOffsetMetres / (a.lateralOffsetMetres - b.lateralOffsetMetres);
  return {std::lerp(a.chart[0], b.chart[0], t), std::lerp(a.chart[1], b.chart[1], t)};
}

void IntersectTriangle(const std::array<uint32_t, 3>& indices, const std::vector<SectionPosition>& vertices,
                       size_t triangleIndex, double lengthMetres, PlaneEdges& edges,
                       std::vector<SiteSectionGeologySegment>& segments) {
  const std::array positions{vertices.at(indices[0]), vertices.at(indices[1]), vertices.at(indices[2])};
  const auto onPlane = [](const SectionPosition& p) { return p.lateralOffsetMetres == 0.0; };
  const auto onCount = std::ranges::count_if(positions, onPlane);
  if (onCount >= 2) {
    for (size_t i = 0; i < positions.size(); ++i) {
      const auto& a = positions[i];
      const auto& b = positions[(i + 1) % positions.size()];
      if (!onPlane(a) || !onPlane(b)) continue;
      const auto* third = onCount == 3 ? &positions[(i + 2) % positions.size()].chart : nullptr;
      RecordPlaneEdge(edges, a.chart, b.chart, third, triangleIndex);
    }
    return;
  }

  std::array<ChartPoint, 2> endpoints{};
  size_t count = 0;
  for (size_t i = 0; i < indices.size(); ++i) {
    const size_t next = (i + 1) % indices.size();
    const auto& a = positions[i];
    const auto& b = positions[next];
    if (onPlane(a)) endpoints[count++] = a.chart;
    if (!onPlane(a) && !onPlane(b) &&
        std::signbit(a.lateralOffsetMetres) != std::signbit(b.lateralOffsetMetres)) {
      // Evaluate a shared triangle edge from the same vertex order.
      endpoints[count++] = indices[i] < indices[next] ? InterpolateCrossing(a, b) : InterpolateCrossing(b, a);
    }
  }
  if (count == 2) ClipSegment(segments, endpoints[0], endpoints[1], lengthMetres, triangleIndex);
}

[[nodiscard]] std::vector<SiteSectionGeologySegment> IntersectSurface(const SiteGeologySurface& surface,
    const SectionProjector& projector, double heightOffsetMetres, std::stop_token stop) {
  std::vector<SectionPosition> vertices;
  vertices.reserve(surface.verticesMetres.size());
  for (const auto& vertex : surface.verticesMetres) {
    if ((vertices.size() & 1023u) == 0) checkModelImportCancellation(stop);
    vertices.push_back(projector.project(vertex, heightOffsetMetres));
  }
  PlaneEdges edges;
  std::vector<SiteSectionGeologySegment> segments;
  for (size_t triangle = 0; triangle < surface.triangles.size(); ++triangle) {
    if ((triangle & 1023u) == 0) checkModelImportCancellation(stop);
    IntersectTriangle(surface.triangles[triangle], vertices, triangle, projector.lengthMetres, edges, segments);
  }
  // A coplanar patch contributes its outline. Internal triangulation edges
  // shared by faces on both sides of the edge are not geological contacts.
  size_t edgeIndex = 0;
  for (const auto& [points, edge] : edges) {
    if ((edgeIndex++ & 1023u) == 0) checkModelImportCancellation(stop);
    const bool outline = edge.coplanarLeft != edge.coplanarRight;
    if (outline || (edge.crossesPlane && !edge.coplanarLeft && !edge.coplanarRight)) {
      ClipSegment(segments, points.first, points.second, projector.lengthMetres, edge.triangleIndex);
    }
  }
  const auto coordinates = [](const SiteSectionGeologySegment& line) {
    return std::tie(line.fromStationMetres, line.toStationMetres, line.fromElevationMetres, line.toElevationMetres);
  };
  std::ranges::sort(segments, [&](const auto& a, const auto& b) {
    const auto first = coordinates(a), second = coordinates(b);
    return first == second ? a.triangleIndex < b.triangleIndex : first < second;
  });
  segments.erase(std::ranges::unique(segments, {}, coordinates).begin(), segments.end());
  return segments;
}

} // namespace

SiteSectionGeologyResult BuildSiteSectionGeology(const SiteFrame& frame, const SiteSection& section,
                                                std::span<const SiteSectionGeologyInput> inputs,
                                                std::stop_token stop) {
  ValidateSiteFrame(frame);
  if (!std::isfinite(section.geologyHalfWidthMetres) || section.geologyHalfWidthMetres < 0.0)
    throw std::invalid_argument("Geology corridor half-width must be finite and nonnegative.");
  if (inputs.size() > kMaxSiteLayers)
    throw std::invalid_argument("The number of geology sources exceeds the site layer limit.");
  const SectionProjector projector(section);
  SiteSectionGeologyResult result{.lengthMetres = projector.lengthMetres,
      .halfWidthMetres = section.geologyHalfWidthMetres};
  result.datasets.reserve(inputs.size());
  size_t intervalCount = 0, segmentCount = 0;
  for (const auto& input : inputs) {
    checkModelImportCancellation(stop);
    if (input.layerKey.empty() || !input.source)
      throw std::invalid_argument("A geology section requires loaded sources and stable layer keys.");
    SiteSectionGeologyDataset dataset{.input = input};
    if (NormalizeSiteReference(input.source->horizontalReference) != NormalizeSiteReference(frame.horizontalReference)) {
      dataset.diagnostic = "The geology source uses a different projected horizontal reference.";
    } else if (const auto heightOffset = HeightOffset(input, frame)) {
      ProjectBoreholes(dataset, projector, result.halfWidthMetres, *heightOffset, intervalCount, stop);
      for (size_t index = 0; index < input.source->surfaces.size(); ++index) {
        auto segments = IntersectSurface(input.source->surfaces[index], projector, *heightOffset, stop);
        if (segments.size() > kMaxSiteSectionGeologySegments - segmentCount)
          throw std::invalid_argument("The section intersects too many interpreted surface segments. Shorten the section.");
        segmentCount += segments.size();
        if (!segments.empty()) dataset.surfaces.push_back({index, std::move(segments)});
      }
    } else {
      dataset.diagnostic = "A qualified geology height reference is required to show section elevations.";
    }
    result.datasets.push_back(std::move(dataset));
  }
  checkModelImportCancellation(stop);
  return result;
}

} // namespace container::util
