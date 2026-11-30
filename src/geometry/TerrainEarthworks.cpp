#include "Container/geometry/TerrainEarthworks.h"

#include "TerrainGrid.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::geometry {
namespace {

using Point = glm::dvec2;
using Triangle = std::array<Point, 3>;

constexpr uint32_t kMaxEarthworksCellVisits = 16'000'000;

[[nodiscard]] double Cross(Point a, Point b) {
  return a.x * b.y - a.y * b.x;
}

[[nodiscard]] double Side(Point a, Point b, Point point) {
  return Cross(b - a, point - a);
}

[[nodiscard]] bool InBounds(Point a, Point b, Point point) {
  return point.x >= (std::min)(a.x, b.x) && point.x <= (std::max)(a.x, b.x) &&
         point.y >= (std::min)(a.y, b.y) && point.y <= (std::max)(a.y, b.y);
}

[[nodiscard]] bool Crosses(Point a, Point b, Point c, Point d) {
  const double cSide = Side(a, b, c), dSide = Side(a, b, d);
  const double aSide = Side(c, d, a), bSide = Side(c, d, b);
  if (cSide == 0.0 && InBounds(a, b, c)) return true;
  if (dSide == 0.0 && InBounds(a, b, d)) return true;
  if (aSide == 0.0 && InBounds(c, d, a)) return true;
  if (bSide == 0.0 && InBounds(c, d, b)) return true;
  const auto opposite = [](double first, double second) {
    return (first < 0.0 && second > 0.0) || (first > 0.0 && second < 0.0);
  };
  return opposite(cSide, dSide) && opposite(aSide, bSide);
}

[[nodiscard]] std::vector<Triangle> Triangulate(std::vector<Point> ring) {
  for (size_t i = 0; i < ring.size(); ++i) {
    const auto next = (i + 1) % ring.size();
    if (ring[i] == ring[next])
      throw std::invalid_argument("The analysis boundary contains a repeated consecutive vertex.");
    for (size_t j = i + 2; j < ring.size(); ++j) {
      const auto end = (j + 1) % ring.size();
      if (end != i && Crosses(ring[i], ring[next], ring[j], ring[end]))
        throw std::invalid_argument("The analysis boundary must be a simple polygon without crossing edges.");
    }
  }
  double doubledArea = 0.0;
  for (size_t i = 1; i + 1 < ring.size(); ++i)
    doubledArea += Side(ring[0], ring[i], ring[i + 1]);
  if (!std::isfinite(doubledArea) || doubledArea == 0.0)
    throw std::invalid_argument("The analysis boundary must enclose a finite positive area.");
  if (doubledArea < 0.0) std::reverse(ring.begin(), ring.end());

  std::vector<Triangle> triangles;
  triangles.reserve(ring.size() - 2);
  while (ring.size() > 3) {
    bool removed = false;
    for (size_t i = 0; i < ring.size(); ++i) {
      const Triangle triangle{ring[(i + ring.size() - 1) % ring.size()], ring[i],
                              ring[(i + 1) % ring.size()]};
      const double turn = Side(triangle[0], triangle[1], triangle[2]);
      if (turn < 0.0) continue;
      if (turn == 0.0) {
        if (!InBounds(triangle[0], triangle[2], triangle[1]))
          throw std::invalid_argument("The analysis boundary doubles back along one of its edges.");
      } else {
        const auto containsOtherVertex = [&](Point point) {
          return point != triangle[0] && point != triangle[1] && point != triangle[2] &&
              Side(triangle[0], triangle[1], point) >= 0.0 &&
              Side(triangle[1], triangle[2], point) >= 0.0 &&
              Side(triangle[2], triangle[0], point) >= 0.0;
        };
        if (std::any_of(ring.begin(), ring.end(), containsOtherVertex)) continue;
        triangles.push_back(triangle);
      }
      ring.erase(ring.begin() + i);
      removed = true;
      break;
    }
    if (!removed)
      throw std::invalid_argument("The analysis boundary could not be triangulated.");
  }
  if (Side(ring[0], ring[1], ring[2]) > 0.0)
    triangles.push_back({ring[0], ring[1], ring[2]});
  return triangles;
}

struct Polygon {
  // Three boundary vertices, then at most one extra vertex per clipping plane
  // (four report-cell edges, six raster triangle edges, one tolerance edge).
  std::array<Point, 14> points{};
  size_t count{};

  [[nodiscard]] const Point* begin() const { return points.data(); }
  [[nodiscard]] const Point* end() const { return points.data() + count; }

  void append(Point point) {
    if (count == points.size())
      throw std::invalid_argument("Terrain intersections exceed the supported numeric precision.");
    points[count++] = point;
  }
};

template <class Distance>
[[nodiscard]] Polygon Clip(const Polygon& polygon, Distance distance) {
  Polygon clipped;
  if (polygon.count < 3) return clipped;
  const auto signedDistance = [&](Point point) {
    const double value = distance(point);
    if (!std::isfinite(value))
      throw std::invalid_argument("Terrain intersections exceed the supported numeric range.");
    return value;
  };
  Point previous = polygon.points[polygon.count - 1];
  double previousSide = signedDistance(previous);
  for (Point current : polygon) {
    const double currentSide = signedDistance(current);
    if ((previousSide < 0.0 && currentSide > 0.0) || (previousSide > 0.0 && currentSide < 0.0)) {
      const double previousMagnitude = std::abs(previousSide);
      const double currentMagnitude = std::abs(currentSide);
      const double magnitudeSum = previousMagnitude + currentMagnitude;
      const double t = std::isfinite(magnitudeSum) ? previousMagnitude / magnitudeSum
          : (previousMagnitude / 2.0) / (previousMagnitude / 2.0 + currentMagnitude / 2.0);
      clipped.append(previous + (current - previous) * t);
    }
    if (currentSide >= 0.0) clipped.append(current);
    previous = current;
    previousSide = currentSide;
  }
  return clipped;
}

[[nodiscard]] Polygon ClipTriangle(Polygon polygon, const Triangle& triangle) {
  for (size_t edge = 0; edge < triangle.size() && polygon.count >= 3; ++edge) {
    const Point a = triangle[edge], b = triangle[(edge + 1) % triangle.size()];
    polygon = Clip(polygon, [=](Point point) { return Side(a, b, point); });
  }
  return polygon;
}

template <class Function>
[[nodiscard]] double Integrate(const Polygon& polygon, Function value) {
  if (polygon.count < 3) return 0.0;
  const auto origin = polygon.points[0];
  const auto firstValue = value(origin) / 3.0;
  auto previousValue = value(polygon.points[1]) / 3.0;
  double sum = 0.0;
  for (size_t i = 2; i < polygon.count; ++i) {
    const auto nextValue = value(polygon.points[i]) / 3.0;
    const double signedArea = 0.5 * Side(origin, polygon.points[i - 1], polygon.points[i]);
    if (!std::isfinite(signedArea))
      throw std::invalid_argument("Terrain support area exceeds the supported numeric range.");
    const double area = (std::max)(0.0, signedArea);
    sum += area * (firstValue + previousValue + nextValue);
    previousValue = nextValue;
  }
  return sum;
}

[[nodiscard]] double Area(const Polygon& polygon) {
  return Integrate(polygon, [](Point) { return 1.0; });
}

struct Range {
  uint32_t firstColumn{}, firstRow{}, endColumn{}, endRow{};
};

template <class Points, class ProjectToGrid>
[[nodiscard]] Range CandidateCells(const Points& points, uint32_t columns, uint32_t rows,
                                   ProjectToGrid toGrid) {
  Point lower(std::numeric_limits<double>::infinity()), upper(-std::numeric_limits<double>::infinity());
  for (Point point : points) {
    const auto pixel = toGrid(point);
    if (!detail::finite(pixel))
      throw std::invalid_argument("Terrain coordinates exceed the supported numeric range.");
    lower = {(std::min)(lower.x, pixel.x), (std::min)(lower.y, pixel.y)};
    upper = {(std::max)(upper.x, pixel.x), (std::max)(upper.y, pixel.y)};
  }
  const auto clamp = [](double value, uint32_t count) {
    return static_cast<uint32_t>(std::clamp(value, 0.0, static_cast<double>(count)));
  };
  return {clamp(std::floor(lower.x), columns), clamp(std::floor(lower.y), rows),
          clamp(std::ceil(upper.x), columns), clamp(std::ceil(upper.y), rows)};
}

struct Terrain {
  detail::Grid grid;
  double scale;
  double offset;
  bool reverse;

  Terrain(const TerrainEarthworksSurface& surface, Point origin)
      : grid(surface.grid, origin), scale(surface.metresPerElevationUnit),
        offset(surface.heightOffsetMetres), reverse(Cross(grid.projectedFromPixel[0],
                                                           grid.projectedFromPixel[1]) < 0.0) {
    if (!std::isfinite(scale) || scale <= 0.0 || !std::isfinite(offset))
      throw std::invalid_argument("Terrain elevation scale and offset must convert to finite metres.");
  }

  [[nodiscard]] Range cells(const Polygon& polygon) const {
    return CandidateCells(polygon, grid.view.width - 1, grid.view.height - 1,
                         [this](Point point) { return grid.pixel(point); });
  }
};

struct Face {
  Triangle footprint;
  Point pixel;
  Point slope;
  double height;
};

[[nodiscard]] std::array<Face, 2> Faces(const Terrain& terrain, uint32_t column, uint32_t row) {
  const auto pixel = Point(column, row);
  const auto& grid = terrain.grid;
  const auto a = grid.projected(pixel);
  const auto b = grid.projected(pixel + Point(1, 0));
  const auto c = grid.projected(pixel + Point(0, 1));
  const auto d = grid.projected(pixel + Point(1, 1));
  if (!detail::finite(a) || !detail::finite(b) || !detail::finite(c) || !detail::finite(d))
    throw std::invalid_argument("Terrain coordinates exceed the supported numeric range.");
  const Triangle first = terrain.reverse ? Triangle{a, d, b} : Triangle{a, b, d};
  const Triangle second = terrain.reverse ? Triangle{a, c, d} : Triangle{a, d, c};
  if (Side(first[0], first[1], first[2]) <= 0.0 || Side(second[0], second[1], second[2]) <= 0.0)
    throw std::invalid_argument("Terrain cell edges collapse at the available coordinate precision.");
  const auto planes = detail::planes(grid, column, row);
  return {{{first, pixel, planes.firstSlope, planes.a}, {second, pixel, planes.secondSlope, planes.a}}};
}

struct CellSums {
  double boundary{}, covered{}, difference{}, cut{}, fill{};

  [[nodiscard]] TerrainEarthworksCell summarize() const {
    if (!std::isfinite(boundary) || !std::isfinite(covered) || !std::isfinite(difference) ||
        !std::isfinite(cut) || !std::isfinite(fill))
      throw std::invalid_argument("Cut-and-fill totals exceed the supported numeric range.");
    const double coveredArea = (std::min)(covered, boundary);
    const double mean = covered > 0.0 ? difference / covered : 0.0;
    if (!std::isfinite(mean))
      throw std::invalid_argument("Cut-and-fill mean depth exceeds the supported numeric range.");
    return {boundary, coveredArea, boundary - coveredArea, cut, fill, mean};
  }
};

void IntegratePair(const Polygon& support, const Terrain& existing, const Face& oldFace,
                   const Terrain& proposed, const Face& newFace, double tolerance, CellSums& sums) {
  const double supportedArea = Area(support);
  if (supportedArea == 0.0) return;
  const double base = existing.scale == proposed.scale
      ? (newFace.height - oldFace.height) * proposed.scale
      : newFace.height * proposed.scale - oldFace.height * existing.scale;
  const double levelShift = proposed.offset - existing.offset;
  const auto difference = [&](Point point) {
    const double oldChange = detail::evaluatePlane(0.0, oldFace.slope, existing.grid.pixel(point) - oldFace.pixel);
    const double newChange = detail::evaluatePlane(0.0, newFace.slope, proposed.grid.pixel(point) - newFace.pixel);
    const double value = (base + levelShift) + (newChange * proposed.scale - oldChange * existing.scale);
    if (!std::isfinite(value))
      throw std::invalid_argument("Terrain height differences exceed the supported numeric range.");
    return value;
  };
  sums.covered += supportedArea;
  sums.difference += Integrate(support, difference);
  for (const double sign : {-1.0, 1.0}) {
    const auto signedDepth = [&](Point point) { return sign * difference(point); };
    const auto beyondTolerance = [&](Point point) { return signedDepth(point) - tolerance; };
    if (std::none_of(support.begin(), support.end(), [&](Point p) { return beyondTolerance(p) > 0.0; }))
      continue;
    const auto contributing = Clip(support, beyondTolerance);
    (sign < 0.0 ? sums.cut : sums.fill) += Integrate(contributing, signedDepth);
  }
}

struct Work {
  std::stop_token stop;
  uint32_t visits{};

  void visit() {
    if (++visits > kMaxEarthworksCellVisits)
      throw std::invalid_argument("The terrain overlap exceeds the analysis work limit. Use a smaller boundary or a coarser grid.");
    if ((visits & 255u) == 0) util::checkModelImportCancellation(stop);
  }
};

void CompareSurfaces(const Polygon& site, const Terrain& existing, const Terrain& proposed,
                     double tolerance, CellSums& sums, Work& work) {
  if (!existing.grid.hasCells() || !proposed.grid.hasCells()) return;
  const auto oldRange = existing.cells(site);
  for (auto row = oldRange.firstRow; row < oldRange.endRow; ++row) {
    for (auto column = oldRange.firstColumn; column < oldRange.endColumn; ++column) {
      work.visit();
      if (!existing.grid.completeCell(column, row)) continue;
      for (const auto& oldFace : Faces(existing, column, row)) {
        const auto oldSupport = ClipTriangle(site, oldFace.footprint);
        if (oldSupport.count < 3) continue;
        const auto newRange = proposed.cells(oldSupport);
        for (auto otherRow = newRange.firstRow; otherRow < newRange.endRow; ++otherRow) {
          for (auto otherColumn = newRange.firstColumn; otherColumn < newRange.endColumn; ++otherColumn) {
            work.visit();
            if (!proposed.grid.completeCell(otherColumn, otherRow)) continue;
            for (const auto& newFace : Faces(proposed, otherColumn, otherRow)) {
              const auto support = ClipTriangle(oldSupport, newFace.footprint);
              IntegratePair(support, existing, oldFace, proposed, newFace, tolerance, sums);
            }
          }
        }
      }
    }
  }
}

[[nodiscard]] TerrainEarthworksResult Analyze(const TerrainEarthworksSurface& oldSurface,
    const TerrainEarthworksSurface& newSurface, const TerrainEarthworksSettings& settings, std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  const size_t vertexCount = settings.boundaryMetres.size();
  if (vertexCount < 3 || vertexCount > kMaxTerrainEarthworksBoundaryVertices)
    throw std::invalid_argument("The analysis boundary must contain 3 to 64 vertices.");
  const double spacing = settings.cellSizeMetres;
  if (!std::isfinite(spacing * spacing) || spacing * spacing <= 0.0 || spacing <= 0.0 ||
      !std::isfinite(settings.toleranceMetres) || settings.toleranceMetres < 0.0)
    throw std::invalid_argument("Set a finite positive grid spacing and a finite nonnegative tolerance.");

  Point lower(std::numeric_limits<double>::infinity()), upper(-std::numeric_limits<double>::infinity());
  for (const auto& point : settings.boundaryMetres) {
    if (!std::isfinite(point[0]) || !std::isfinite(point[1]))
      throw std::invalid_argument("Boundary coordinates must be finite.");
    lower = {(std::min)(lower.x, point[0]), (std::min)(lower.y, point[1])};
    upper = {(std::max)(upper.x, point[0]), (std::max)(upper.y, point[1])};
  }
  const Point size = glm::ceil((upper - lower) / spacing);
  if (size.x <= 0.0 || size.y <= 0.0)
    throw std::invalid_argument("The analysis boundary must enclose a positive area.");
  if (!detail::finite(size) || size.x * size.y > kMaxTerrainEarthworksGridCells)
    throw std::invalid_argument("The analysis grid exceeds 65,536 cells. Increase the grid spacing or shrink the boundary.");

  TerrainEarthworksResult result;
  result.settings = settings;
  result.originMetres = {lower.x, lower.y};
  result.width = static_cast<uint32_t>(size.x);
  result.height = static_cast<uint32_t>(size.y);
  std::vector<CellSums> sums(static_cast<size_t>(result.width) * result.height);
  std::vector<Point> ring;
  ring.reserve(vertexCount);
  for (const auto& point : settings.boundaryMetres) ring.emplace_back(Point(point[0], point[1]) - lower);
  const Terrain existing(oldSurface, lower), proposed(newSurface, lower);
  Work work{stop};
  for (const auto& triangle : Triangulate(std::move(ring))) {
    Polygon boundary;
    for (Point point : triangle) boundary.append(point);
    const auto range = CandidateCells(triangle, result.width, result.height,
                                     [=](Point p) { return p / spacing; });
    for (auto row = range.firstRow; row < range.endRow; ++row) {
      for (auto column = range.firstColumn; column < range.endColumn; ++column) {
        work.visit();
        const Point first = Point(column, row) * spacing;
        const Point last = Point(column + 1, row + 1) * spacing;
        auto piece = Clip(boundary, [=](Point p) { return p.x - first.x; });
        piece = Clip(piece, [=](Point p) { return last.x - p.x; });
        piece = Clip(piece, [=](Point p) { return p.y - first.y; });
        piece = Clip(piece, [=](Point p) { return last.y - p.y; });
        const double area = Area(piece);
        if (area == 0.0) continue;
        auto& cell = sums[static_cast<size_t>(row) * result.width + column];
        cell.boundary += area;
        CompareSurfaces(piece, existing, proposed, settings.toleranceMetres, cell, work);
      }
    }
  }
  CellSums totals;
  result.cells.reserve(sums.size());
  for (const auto& cell : sums) {
    const auto values = cell.summarize();
    result.cells.push_back(values);
    totals.boundary += cell.boundary;
    totals.covered += values.coveredAreaSquareMetres;
    totals.cut += cell.cut;
    totals.fill += cell.fill;
    totals.difference += values.meanDifferenceMetres * values.coveredAreaSquareMetres;
  }
  result.totals = totals.summarize();
  util::checkModelImportCancellation(stop);
  return result;
}

} // namespace

bool AnalyzeTerrainEarthworks(const TerrainEarthworksSurface& existing, const TerrainEarthworksSurface& proposed,
                              const TerrainEarthworksSettings& settings, TerrainEarthworksResult& result,
                              std::string& error, std::stop_token stop) {
  try {
    result = Analyze(existing, proposed, settings, stop);
    error.clear();
    return true;
  } catch (const util::ModelImportCancelled&) {
    error = "Cut-and-fill analysis cancelled.";
  } catch (const std::invalid_argument& failure) {
    error = failure.what();
  }
  return false;
}

} // namespace container::geometry
