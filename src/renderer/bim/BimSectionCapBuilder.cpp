#include "Container/renderer/bim/BimSectionCapBuilder.h"
#include "BimSectionIntersection.h"
#include "Container/renderer/bim/MeasurementPlanarArea.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <utility>

namespace container::renderer {

[[nodiscard]] glm::vec4 normalizedSectionCapPlane(glm::vec4 plane) {
  const glm::vec3 normal{plane};
  const float length = glm::length(normal);
  if (!std::isfinite(length) || length <= 1.0e-6f) {
    return {0.0f, 1.0f, 0.0f, 0.0f};
  }
  return plane / length;
}

bool appendBimSectionCapClipPlane(BimSectionCapBuildOptions& options,
                                  glm::vec4 plane) {
  if (options.clipPlaneCount >= options.clipPlanes.size()) {
    return false;
  }
  if (options.clipPlaneCount == 0u) {
    options.sectionPlane = plane;
  }
  options.clipPlanes[options.clipPlaneCount] = plane;
  ++options.clipPlaneCount;
  return true;
}

[[nodiscard]] BimSectionCapGeneratedMesh BimSectionCapBuilder::build(
    std::span<const BimSectionCapTriangle> triangles,
    const BimSectionCapBuildOptions& options) const {
  if (options.invertedBoxClip) {
    return {};
  }

  struct Segment {
    uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
    uint32_t materialIndex{kInvalidBimSectionCapMaterialIndex};
    glm::vec3 a{0.0f};
    glm::vec3 b{0.0f};
  };

  struct SurfaceKey {
    uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
    uint32_t materialIndex{kInvalidBimSectionCapMaterialIndex};

    [[nodiscard]] bool operator<(const SurfaceKey& other) const {
      if (objectIndex != other.objectIndex) {
        return objectIndex < other.objectIndex;
      }
      return materialIndex < other.materialIndex;
    }
  };

  constexpr float kDistanceEpsilon = 1.0e-5f;
  constexpr float kPointMergeEpsilon2 = 1.0e-10f;
  constexpr float kMinSegmentLength2 = 1.0e-8f;

  BimSectionCapGeneratedMesh mesh{};
  std::array<glm::vec4, kBimSectionCapMaxPlanes> clipPlanes{};
  uint32_t clipPlaneCount =
      std::min<uint32_t>(options.clipPlaneCount,
                         static_cast<uint32_t>(clipPlanes.size()));
  if (clipPlaneCount == 0u) {
    clipPlaneCount = 1u;
    clipPlanes[0] = normalizedSectionCapPlane(options.sectionPlane);
  } else {
    for (uint32_t planeIndex = 0; planeIndex < clipPlaneCount; ++planeIndex) {
      clipPlanes[planeIndex] =
          normalizedSectionCapPlane(options.clipPlanes[planeIndex]);
    }
  }

  auto sanitizeSpacing = [](float spacing, float fallback) {
    return std::max(std::isfinite(spacing) ? spacing : fallback, 0.001f);
  };
  auto sanitizeAngle = [](float angle, float fallback) {
    return std::isfinite(angle) ? angle : fallback;
  };
  auto sanitizeColor = [](const glm::vec3& color, const glm::vec3& fallback) {
    return std::isfinite(color.x) && std::isfinite(color.y) &&
                   std::isfinite(color.z)
               ? color
               : fallback;
  };
  const float fallbackSpacing = sanitizeSpacing(options.hatchSpacing, 0.25f);
  const float fallbackHatchAngle =
      sanitizeAngle(options.hatchAngleRadians, 0.7853982f);
  const glm::vec3 fallbackFillColor =
      sanitizeColor(options.fillColor, {0.06f, 0.08f, 0.10f});
  const float fallbackFillOpacity =
      std::isfinite(options.fillOpacity)
          ? std::clamp(options.fillOpacity, 0.0f, 1.0f)
          : 0.82f;
  const glm::vec3 fallbackHatchColor =
      sanitizeColor(options.hatchColor, {0.08f, 0.08f, 0.08f});

  auto resolveStyle = [&](uint32_t objectIndex, uint32_t materialIndex) {
    BimSectionCapDrawStyle style{
        .objectIndex = objectIndex,
        .materialIndex = materialIndex,
        .fillColor = fallbackFillColor,
        .fillOpacity = fallbackFillOpacity,
        .hatchSpacing = fallbackSpacing,
        .hatchAngleRadians = fallbackHatchAngle,
        .hatchColor = fallbackHatchColor,
    };
    for (const BimSectionCapMaterialStyle& materialStyle :
         options.materialStyles) {
      if (materialStyle.materialIndex != materialIndex) {
        continue;
      }
      style.fillColor = materialStyle.fillColor;
      style.fillOpacity =
          std::isfinite(materialStyle.fillOpacity)
              ? std::clamp(materialStyle.fillOpacity, 0.0f, 1.0f)
              : style.fillOpacity;
      style.hatchSpacing =
          sanitizeSpacing(materialStyle.hatchSpacing, fallbackSpacing);
      style.hatchAngleRadians =
          sanitizeAngle(materialStyle.hatchAngleRadians, fallbackHatchAngle);
      style.hatchColor = materialStyle.hatchColor;
      break;
    }
    return style;
  };

  auto finitePoint = [](const glm::vec3& point) {
    return std::isfinite(point.x) && std::isfinite(point.y) &&
           std::isfinite(point.z);
  };

  auto signedDistanceToPlane = [](const glm::vec4& plane,
                                  const glm::vec3& point) {
    return glm::dot(glm::vec3{plane}, point) + plane.w;
  };

  auto clipPolygonToPlane = [&](const std::vector<glm::vec3>& polygon,
                                const glm::vec4& plane) {
    std::vector<glm::vec3> clipped;
    if (polygon.empty()) {
      return clipped;
    }
    clipped.reserve(polygon.size() + 1u);

    auto appendPoint = [&](const glm::vec3& point) {
      if (clipped.empty() ||
          glm::dot(clipped.back() - point, clipped.back() - point) >
              kPointMergeEpsilon2) {
        clipped.push_back(point);
      }
    };

    const auto distance = [&](const glm::vec3& point) {
      const float value = signedDistanceToPlane(plane, point);
      return std::abs(value) <= kDistanceEpsilon ? 0.0f : value;
    };
    glm::vec3 previous = polygon.back();
    float previousDistance = distance(previous);
    for (const glm::vec3& current : polygon) {
      const float currentDistance = distance(current);
      const bool previousInside = previousDistance >= 0.0f;
      const bool currentInside = currentDistance >= 0.0f;
      if (previousInside != currentInside) {
        // Interpolate from the inside endpoint on both sides of a shared edge.
        const auto& inside = previousInside ? previous : current;
        const auto& outside = previousInside ? current : previous;
        const float insideDistance = previousInside ? previousDistance : currentDistance;
        const float outsideDistance = previousInside ? currentDistance : previousDistance;
        appendPoint(inside + (outside - inside) *
                                 (insideDistance / (insideDistance - outsideDistance)));
      }
      if (currentInside) {
        appendPoint(current);
      }
      previous = current;
      previousDistance = currentDistance;
    }
    if (clipped.size() > 1u &&
        glm::dot(clipped.front() - clipped.back(),
                 clipped.front() - clipped.back()) <= kPointMergeEpsilon2) {
      clipped.pop_back();
    }
    return clipped;
  };

  for (uint32_t capPlaneIndex = 0; capPlaneIndex < clipPlaneCount;
       ++capPlaneIndex) {
    const glm::vec4 plane = clipPlanes[capPlaneIndex];
    const glm::vec3 normal{plane};
    const glm::dvec3 planeNormal{normal};
    const glm::dvec3 basisSeed = std::abs(planeNormal.y) < 0.9
        ? glm::dvec3{0.0, 1.0, 0.0} : glm::dvec3{1.0, 0.0, 0.0};
    const glm::dvec3 u = glm::normalize(glm::cross(basisSeed, planeNormal));
    const glm::dvec3 v = glm::normalize(glm::cross(planeNormal, u));
    const glm::dvec3 origin =
        planeNormal * (-static_cast<double>(plane.w) / glm::dot(planeNormal, planeNormal));

    std::vector<Segment> segments;
    segments.reserve(triangles.size());

    for (const BimSectionCapTriangle& triangle : triangles) {
      if (triangle.objectIndex == std::numeric_limits<uint32_t>::max() ||
          !finitePoint(triangle.p0) || !finitePoint(triangle.p1) ||
          !finitePoint(triangle.p2)) {
        continue;
      }

      const std::array<glm::vec3, 3> points{
          triangle.p0, triangle.p1, triangle.p2};
      const std::array<float, 3> distances{
          signedDistanceToPlane(plane, points[0]),
          signedDistanceToPlane(plane, points[1]),
          signedDistanceToPlane(plane, points[2])};
      if (const auto crossing = bim_drawing::triangleSectionSegment(
              points, distances, kDistanceEpsilon, kMinSegmentLength2)) {
        segments.push_back(Segment{triangle.objectIndex, triangle.materialIndex,
                                   (*crossing)[0], (*crossing)[1]});
      }
    }

    if (segments.empty()) {
      continue;
    }

    std::map<SurfaceKey, std::vector<Segment>> segmentsBySurface;
    for (const Segment& segment : segments) {
      segmentsBySurface[SurfaceKey{segment.objectIndex,
                                   segment.materialIndex}]
          .push_back(segment);
    }

    auto addVertex = [&](const glm::vec3& position,
                         const glm::vec3& color) -> uint32_t {
      container::geometry::Vertex vertex{};
      vertex.position = position + normal * options.capOffset;
      vertex.normal = normal;
      vertex.color = color;
      const uint32_t index = static_cast<uint32_t>(std::min<size_t>(
          mesh.vertices.size(), std::numeric_limits<uint32_t>::max()));
      mesh.vertices.push_back(vertex);
      return index;
    };

    auto toPlane2 = [&](const glm::vec3& point) {
      const glm::dvec3 relative = glm::dvec3{point} - origin;
      return glm::dvec2{glm::dot(relative, u), glm::dot(relative, v)};
    };
    auto toPlane3 = [&](const glm::dvec2& point) {
      return glm::vec3{origin + u * point.x + v * point.y};
    };

    using FillTriangle = std::array<glm::vec3, 3>;
    bool hasMarkerExtents = false;
    glm::dvec2 markerMin{std::numeric_limits<double>::max()};
    glm::dvec2 markerMax{std::numeric_limits<double>::lowest()};
    auto expandMarkerExtents = [&](const FillTriangle& triangle) {
      for (const glm::vec3& point : triangle) {
        const glm::dvec2 planePoint = toPlane2(point);
        markerMin = glm::min(markerMin, planePoint);
        markerMax = glm::max(markerMax, planePoint);
        hasMarkerExtents = true;
      }
    };
    auto appendSectionMarker = [&]() {
      if (!options.sectionMarkersEnabled || !hasMarkerExtents ||
          !std::isfinite(markerMin.x) || !std::isfinite(markerMin.y) ||
          !std::isfinite(markerMax.x) || !std::isfinite(markerMax.y)) {
        return;
      }
      const glm::dvec2 extent = markerMax - markerMin;
      const double markerPadding =
          std::max({0.25, extent.x * 0.2, extent.y * 0.2});
      const double markerV = markerMax.y + markerPadding;
      mesh.sectionMarkerLines.push_back(BimSectionMarkerLine{
          .a = toPlane3({markerMin.x - markerPadding, markerV}),
          .b = toPlane3({markerMax.x + markerPadding, markerV}),
          .color = options.sectionMarkerColor,
          .lineWidth =
              std::max(std::isfinite(options.sectionMarkerLineWidth)
                           ? options.sectionMarkerLineWidth
                           : 2.0f,
                       0.1f),
          .startArrow = true,
          .endArrow = true,
          .sectionPlaneIndex = capPlaneIndex,
      });
    };

    auto appendHatchesForTriangles =
        [&](std::span<const FillTriangle> triangles,
            const BimSectionCapDrawStyle& style, double angle) {
          const glm::dvec2 direction{std::cos(angle), std::sin(angle)};
          const glm::dvec2 lineNormal{-direction.y, direction.x};
          struct HatchTriangle {
            std::array<glm::dvec2, 3> points;
            double minOffset;
            double maxOffset;
          };
          std::vector<HatchTriangle> projected;
          projected.reserve(triangles.size());
          double minOffset = std::numeric_limits<double>::infinity();
          double maxOffset = -minOffset;
          for (const FillTriangle& triangle : triangles) {
            HatchTriangle hatch{};
            for (size_t i = 0; i < triangle.size(); ++i) {
              const auto point = toPlane2(triangle[i]);
              hatch.points[i] = {glm::dot(direction, point), glm::dot(lineNormal, point)};
            }
            const auto [low, high] = std::ranges::minmax_element(
                hatch.points, {}, [](const glm::dvec2& point) { return point.y; });
            hatch.minOffset = low->y;
            hatch.maxOffset = high->y;
            minOffset = std::min(minOffset, hatch.minOffset);
            maxOffset = std::max(maxOffset, hatch.maxOffset);
            projected.push_back(hatch);
          }

          const double spacing = style.hatchSpacing;
          const double firstLine = std::ceil(minOffset / spacing);
          const double lastLine = std::floor(maxOffset / spacing);
          constexpr double lineLimit = 0x1p63;
          if (!std::isfinite(firstLine) || !std::isfinite(lastLine) ||
              firstLine < -lineLimit || lastLine >= lineLimit || firstLine > lastLine) {
            return;
          }

          std::vector<std::pair<double, double>> intervals;
          intervals.reserve(projected.size());
          for (int64_t line = static_cast<int64_t>(firstLine);
               line <= static_cast<int64_t>(lastLine); ++line) {
            const double offset = static_cast<double>(line) * spacing;
            intervals.clear();
            for (const HatchTriangle& triangle : projected) {
              if (offset < triangle.minOffset || offset > triangle.maxOffset) {
                continue;
              }
              double begin = std::numeric_limits<double>::infinity();
              double end = -begin;
              for (size_t i = 0; i < triangle.points.size(); ++i) {
                const auto& a = triangle.points[i];
                const auto& b = triangle.points[(i + 1u) % triangle.points.size()];
                const auto& low = a.y < b.y ? a : b;
                const auto& high = a.y < b.y ? b : a;
                if (low.y == high.y || offset < low.y || offset > high.y) {
                  continue;
                }
                const double hit = std::lerp(low.x, high.x, (offset - low.y) / (high.y - low.y));
                begin = std::min(begin, hit);
                end = std::max(end, hit);
              }
              if (begin < end) {
                intervals.emplace_back(begin, end);
              }
            }
            // Join intervals across triangulation edges while leaving voids open.
            std::ranges::sort(intervals);
            for (size_t i = 0u; i < intervals.size();) {
              auto [begin, end] = intervals[i++];
              while (i < intervals.size()) {
                const auto [nextBegin, nextEnd] = intervals[i];
                const double rounding = 8.0 * std::numeric_limits<double>::epsilon() *
                                        std::max(std::abs(end), std::abs(nextBegin));
                if (nextBegin - end > rounding) {
                  break;
                }
                end = std::max(end, nextEnd);
                ++i;
              }
              const glm::vec3 h0 = toPlane3(direction * begin + lineNormal * offset);
              const glm::vec3 h1 = toPlane3(direction * end + lineNormal * offset);
              if (glm::dot(h0 - h1, h0 - h1) > kMinSegmentLength2) {
                mesh.indices.push_back(addVertex(h0, style.hatchColor));
                mesh.indices.push_back(addVertex(h1, style.hatchColor));
              }
            }
          }
        };

    auto reconstructSegmentLoops =
        [&](const std::vector<Segment>& objectSegments) {
          struct LoopEdge {
            uint32_t a{0};
            uint32_t b{0};
            bool used{false};
          };

          std::vector<glm::vec3> points;
          std::vector<LoopEdge> edges;
          points.reserve(objectSegments.size() * 2u);
          edges.reserve(objectSegments.size());

          auto pointIndexFor = [&](const glm::vec3& point) {
            for (uint32_t index = 0; index < points.size(); ++index) {
              if (glm::dot(points[index] - point, points[index] - point) <=
                  kPointMergeEpsilon2) {
                return index;
              }
            }
            const uint32_t index = static_cast<uint32_t>(std::min<size_t>(
                points.size(), std::numeric_limits<uint32_t>::max()));
            points.push_back(point);
            return index;
          };

          auto addEdge = [&](uint32_t a, uint32_t b) {
            if (a == b) {
              return;
            }
            const uint32_t lo = std::min(a, b);
            const uint32_t hi = std::max(a, b);
            for (const LoopEdge& edge : edges) {
              if (std::min(edge.a, edge.b) == lo &&
                  std::max(edge.a, edge.b) == hi) {
                return;
              }
            }
            edges.push_back(LoopEdge{a, b, false});
          };

          for (const Segment& segment : objectSegments) {
            if (glm::dot(segment.a - segment.b, segment.a - segment.b) <=
                kMinSegmentLength2) {
              continue;
            }
            addEdge(pointIndexFor(segment.a), pointIndexFor(segment.b));
          }

          std::vector<std::vector<glm::vec3>> loops;
          for (size_t edgeIndex = 0; edgeIndex < edges.size(); ++edgeIndex) {
            if (edges[edgeIndex].used) {
              continue;
            }

            edges[edgeIndex].used = true;
            std::vector<uint32_t> loop{edges[edgeIndex].a, edges[edgeIndex].b};
            uint32_t previous = edges[edgeIndex].a;
            uint32_t current = edges[edgeIndex].b;
            bool closed = false;

            for (size_t guard = 0; guard < edges.size(); ++guard) {
              size_t nextEdgeIndex = edges.size();
              uint32_t nextVertex = 0;
              for (size_t candidateIndex = 0; candidateIndex < edges.size();
                   ++candidateIndex) {
                if (edges[candidateIndex].used) {
                  continue;
                }
                const LoopEdge& candidate = edges[candidateIndex];
                if (candidate.a == current || candidate.b == current) {
                  const uint32_t other =
                      candidate.a == current ? candidate.b : candidate.a;
                  if (other == previous && other != loop.front()) {
                    continue;
                  }
                  nextEdgeIndex = candidateIndex;
                  nextVertex = other;
                  break;
                }
              }

              if (nextEdgeIndex == edges.size()) {
                break;
              }
              edges[nextEdgeIndex].used = true;
              if (nextVertex == loop.front()) {
                closed = true;
                break;
              }
              previous = current;
              current = nextVertex;
              loop.push_back(current);
            }

            if (!closed || loop.size() < 3u) {
              continue;
            }

            std::vector<glm::vec3> polygon;
            polygon.reserve(loop.size());
            for (uint32_t pointIndex : loop) {
              polygon.push_back(points[pointIndex]);
            }
            loops.push_back(std::move(polygon));
          }

          return loops;
        };

    struct Contour {
      std::vector<glm::dvec3> points;
      glm::dvec2 min{std::numeric_limits<double>::infinity()};
      glm::dvec2 max{-std::numeric_limits<double>::infinity()};
      double area{};
      size_t parent{std::numeric_limits<size_t>::max()};
      bool hole{false};
    };

    auto containsPoint = [&](const Contour& contour, const glm::dvec2& point) {
      bool inside = false;
      auto previous = glm::dvec2{contour.points.back()};
      for (const auto& vertex : contour.points) {
        const auto current = glm::dvec2{vertex};
        const auto edge = current - previous;
        const auto delta = point - previous;
        const double edgeLength = glm::length(edge);
        const double cross = edge.x * delta.y - edge.y * delta.x;
        const double along = glm::dot(delta, edge);
        const double tolerance = kDistanceEpsilon * edgeLength;
        if (edgeLength > 0.0 && std::abs(cross) <= tolerance &&
            along >= -tolerance && along <= edgeLength * edgeLength + tolerance) {
          return true;
        }
        if ((current.y > point.y) != (previous.y > point.y) &&
            point.x < std::lerp(previous.x, current.x, (point.y - previous.y) / edge.y)) {
          inside = !inside;
        }
        previous = current;
      }
      return inside;
    };

    for (const auto& [surfaceKey, objectSegments] : segmentsBySurface) {
      const uint32_t objectIndex = surfaceKey.objectIndex;
      const BimSectionCapDrawStyle drawStyle =
          resolveStyle(objectIndex, surfaceKey.materialIndex);
      std::vector<Contour> contours;
      for (const auto& loop : reconstructSegmentLoops(objectSegments)) {
        Contour contour;
        contour.points.reserve(loop.size());
        for (const auto& vertex : loop) {
          const glm::dvec2 point = toPlane2(vertex);
          contour.points.emplace_back(point, 0.0);
          contour.min = glm::min(contour.min, point);
          contour.max = glm::max(contour.max, point);
        }
        const glm::dvec2 first{contour.points.front()};
        for (size_t i = 1u; i + 1u < contour.points.size(); ++i) {
          const auto a = glm::dvec2{contour.points[i]} - first;
          const auto b = glm::dvec2{contour.points[i + 1u]} - first;
          contour.area += a.x * b.y - a.y * b.x;
        }
        contour.area = std::abs(contour.area);
        if (std::isfinite(contour.area) && contour.area > 0.0) {
          contours.push_back(std::move(contour));
        }
      }

      // Determine nesting before clipping, which can open a hole at the cut edge.
      std::ranges::stable_sort(contours, std::greater{}, &Contour::area);
      for (size_t i = 1u; i < contours.size(); ++i) {
        auto& loop = contours[i];
        for (size_t j = i; j-- > 0u;) {
          const auto& parent = contours[j];
          if (parent.area > loop.area &&
              glm::all(glm::lessThanEqual(parent.min, loop.min)) &&
              glm::all(glm::greaterThanEqual(parent.max, loop.max)) &&
              containsPoint(parent, glm::dvec2{loop.points.front()})) {
            loop.parent = j;
            loop.hole = !parent.hole;
            break;
          }
        }
      }

      const uint32_t fillFirstIndex = static_cast<uint32_t>(std::min<size_t>(
          mesh.indices.size(), std::numeric_limits<uint32_t>::max()));
      std::vector<std::vector<FillTriangle>> hatchRegions;
      for (size_t i = 0u; i < contours.size(); ++i) {
        if (contours[i].hole) {
          continue;
        }
        std::vector<std::span<const glm::dvec3>> rings{contours[i].points};
        for (size_t j = i + 1u; j < contours.size(); ++j) {
          if (contours[j].parent == i) {
            rings.emplace_back(contours[j].points);
          }
        }

        const auto area = CalculateMeasurementPlanarArea(rings, MeasurementAreaPlane::XY);
        if (area.error != PlanarAreaError::None) {
          continue;
        }
        auto& retained = hatchRegions.emplace_back();
        std::vector<glm::vec3> polygon;
        for (const auto& triangle : area.fillTriangles) {
          polygon.assign({toPlane3(glm::dvec2{triangle[0]}),
                          toPlane3(glm::dvec2{triangle[1]}),
                          toPlane3(glm::dvec2{triangle[2]})});
          for (uint32_t clipIndex = 0u;
               clipIndex < clipPlaneCount && polygon.size() >= 3u; ++clipIndex) {
            if (clipIndex != capPlaneIndex) {
              polygon = clipPolygonToPlane(polygon, clipPlanes[clipIndex]);
            }
          }
          // Clipping a triangle against halfplanes leaves a convex polygon.
          for (size_t j = 1u; j + 1u < polygon.size(); ++j) {
            const FillTriangle clipped{polygon.front(), polygon[j], polygon[j + 1u]};
            const glm::vec3 a = clipped[1] - clipped[0];
            const glm::vec3 b = clipped[2] - clipped[0];
            const glm::vec3 c = clipped[2] - clipped[1];
            if (glm::dot(a, a) <= kMinSegmentLength2 ||
                glm::dot(b, b) <= kMinSegmentLength2 ||
                glm::dot(c, c) <= kMinSegmentLength2 ||
                glm::dot(glm::cross(a, b), normal) <= 0.0f) {
              continue;
            }

            for (const auto& point : clipped) {
              mesh.indices.push_back(addVertex(point, drawStyle.fillColor));
            }
            expandMarkerExtents(clipped);
            retained.push_back(clipped);
          }
        }
      }

      const uint32_t fillIndexCount =
          static_cast<uint32_t>(mesh.indices.size() - fillFirstIndex);
      if (fillIndexCount > 0u) {
        mesh.fillDrawCommands.push_back(DrawCommand{
            .objectIndex = objectIndex,
            .firstIndex = fillFirstIndex,
            .indexCount = fillIndexCount,
            .instanceCount = 1u,
        });
        mesh.fillDrawStyles.push_back(drawStyle);
      }

      const uint32_t hatchFirstIndex = static_cast<uint32_t>(std::min<size_t>(
          mesh.indices.size(), std::numeric_limits<uint32_t>::max()));
      for (const auto& region : hatchRegions) {
        appendHatchesForTriangles(region, drawStyle, drawStyle.hatchAngleRadians);
        if (options.crossHatch) {
          appendHatchesForTriangles(region, drawStyle,
                                    drawStyle.hatchAngleRadians + 1.57079632679);
        }
      }
      const uint32_t hatchIndexCount =
          static_cast<uint32_t>(mesh.indices.size() - hatchFirstIndex);
      if (hatchIndexCount > 0u) {
        mesh.hatchDrawCommands.push_back(DrawCommand{
            .objectIndex = objectIndex,
            .firstIndex = hatchFirstIndex,
            .indexCount = hatchIndexCount,
            .instanceCount = 1u,
        });
        mesh.hatchDrawStyles.push_back(drawStyle);
      }
    }
    appendSectionMarker();
  }

  return mesh;
}

[[nodiscard]] BimSectionCapGeneratedMesh BuildBimSectionCapMesh(
    std::span<const BimSectionCapTriangle> triangles,
    const BimSectionCapBuildOptions& options) {
  return BimSectionCapBuilder{}.build(triangles, options);
}

}  // namespace container::renderer
