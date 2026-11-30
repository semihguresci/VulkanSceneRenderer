#include "Container/geometry/TerrainSurface.h"

#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include <glm/geometric.hpp>
#include <glm/matrix.hpp>
#include <glm/vec2.hpp>
#include <glm/vec4.hpp>

namespace container::geometry {
namespace {

constexpr double kGridEpsilon = 32.0 * std::numeric_limits<double>::epsilon();

[[nodiscard]] bool finite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

[[nodiscard]] bool finite(glm::dvec2 value) {
  return std::isfinite(value.x) && std::isfinite(value.y);
}

struct Grid {
  const TerrainGridView& view;
  glm::dvec2 offset;
  glm::dmat2 projectedFromPixel;
  glm::dmat2 pixelFromProjected;

  explicit Grid(const TerrainGridView& source)
      : view(source),
        offset(source.pixelCenterTransform[0], source.pixelCenterTransform[3]),
        projectedFromPixel(
            glm::dvec2(source.pixelCenterTransform[1], source.pixelCenterTransform[4]),
            glm::dvec2(source.pixelCenterTransform[2], source.pixelCenterTransform[5])) {
    if (view.width == 0 || view.height == 0 ||
        view.width > kMaxTerrainGridSamples / view.height) {
      throw std::invalid_argument("Terrain grid dimensions exceed the supported sample window.");
    }
    const auto samples = static_cast<size_t>(view.width) * view.height;
    if (view.elevations.size() != samples || (!view.valid.empty() && view.valid.size() != samples)) {
      throw std::invalid_argument("Terrain grid samples and validity mask must match the window dimensions.");
    }
    const auto column = projectedFromPixel[0];
    const auto row = projectedFromPixel[1];
    if (!finite(offset) || !finite(column) || !finite(row)) {
      throw std::invalid_argument("Terrain pixel geotransform must be finite.");
    }
    const auto scale = (std::max)({std::abs(column.x), std::abs(column.y),
                                  std::abs(row.x), std::abs(row.y)});
    if (scale == 0.0) {
      throw std::invalid_argument("Terrain pixel geotransform is singular.");
    }
    const glm::dmat2 scaled(column / scale, row / scale);
    if (std::abs(glm::determinant(scaled)) <= kGridEpsilon) {
      throw std::invalid_argument("Terrain pixel geotransform is singular.");
    }
    pixelFromProjected = glm::inverse(scaled) / scale;
    if (!finite(pixelFromProjected[0]) || !finite(pixelFromProjected[1])) {
      throw std::invalid_argument("Terrain pixel geotransform has an unrepresentable inverse.");
    }
  }

  [[nodiscard]] uint32_t vertex(uint32_t column, uint32_t row) const {
    return row * view.width + column;
  }

  [[nodiscard]] bool valid(uint32_t column, uint32_t row) const {
    const uint32_t index = vertex(column, row);
    return (view.valid.empty() || view.valid[index] != 0u) &&
           std::isfinite(view.elevations[index]);
  }

  [[nodiscard]] double height(uint32_t column, uint32_t row) const {
    return view.elevations[vertex(column, row)];
  }

  [[nodiscard]] glm::dvec2 projected(glm::dvec2 pixel) const {
    return {
        std::fma(projectedFromPixel[0].x, pixel.x,
                 std::fma(projectedFromPixel[1].x, pixel.y, offset.x)),
        std::fma(projectedFromPixel[0].y, pixel.x,
                 std::fma(projectedFromPixel[1].y, pixel.y, offset.y)),
    };
  }

  [[nodiscard]] glm::dvec2 pixel(glm::dvec2 coordinate) const {
    return pixelFromProjected * (coordinate - offset);
  }

  [[nodiscard]] glm::dvec2 snap(glm::dvec2 at, glm::dvec2 projectedAt) const {
    const auto coordinateMagnitude = (std::max)({std::abs(offset.x), std::abs(offset.y),
        std::abs(projectedAt.x), std::abs(projectedAt.y)});
    for (glm::length_t axis = 0; axis < 2; ++axis) {
      const double pixelMagnitude = (std::max)(
          std::abs(pixelFromProjected[0][axis]), std::abs(pixelFromProjected[1][axis]));
      const double tolerance = (std::min)(1e-4, KGridTolerance(coordinateMagnitude, pixelMagnitude));
      const double rounded = std::round(at[axis]);
      if (std::abs(at[axis] - rounded) <= tolerance)
        at[axis] = rounded;
    }
    return at;
  }

  [[nodiscard]] bool hasCells() const { return view.width >= 2u && view.height >= 2u; }

  [[nodiscard]] bool completeCell(uint32_t column, uint32_t row) const {
    return valid(column, row) && valid(column + 1u, row) &&
           valid(column, row + 1u) && valid(column + 1u, row + 1u);
  }

 private:
  [[nodiscard]] static double KGridTolerance(double coordinateMagnitude, double pixelMagnitude) {
    return (std::max)(kGridEpsilon, kGridEpsilon * coordinateMagnitude * pixelMagnitude);
  }
};

[[nodiscard]] glm::dmat3 checkedLinear(const glm::dmat4& matrix) {
  for (glm::length_t column = 0; column < 4; ++column) {
    if (!finite(glm::dvec3(matrix[column])) ||
        matrix[column].w != (column == 3 ? 1.0 : 0.0)) {
      throw std::invalid_argument("Terrain registration must be a finite affine transform.");
    }
  }
  const glm::dmat3 linear(matrix);
  const auto determinant = glm::determinant(linear);
  if (!std::isfinite(determinant) || determinant == 0.0) {
    throw std::invalid_argument("Terrain registration is singular.");
  }
  return linear;
}

struct Planes {
  double a;
  glm::dvec2 firstSlope;
  glm::dvec2 secondSlope;
};

[[nodiscard]] Planes planes(const Grid& grid, uint32_t column, uint32_t row) {
  const auto a = grid.height(column, row);
  const auto b = grid.height(column + 1, row);
  const auto c = grid.height(column, row + 1);
  const auto d = grid.height(column + 1, row + 1);
  return {a, {b - a, d - b}, {d - c, c - a}};
}

[[nodiscard]] double evaluatePlane(double a, glm::dvec2 slope, glm::dvec2 at) {
  return std::fma(slope.x, at.x, std::fma(slope.y, at.y, a));
}

struct AxisCells {
  std::array<uint32_t, 2> values{};
  size_t count{};

  [[nodiscard]] const uint32_t* begin() const { return values.data(); }
  [[nodiscard]] const uint32_t* end() const { return values.data() + count; }
};

[[nodiscard]] AxisCells incidentCells(double pixel, uint32_t samples) {
  if (samples < 2u || !std::isfinite(pixel) || pixel < 0.0 || pixel > samples - 1u) return {};
  const auto integer = static_cast<uint32_t>(pixel);
  AxisCells cells;
  if (integer > 0u && pixel == static_cast<double>(integer))
    cells.values[cells.count++] = integer - 1u;
  if (integer < samples - 1u)
    cells.values[cells.count++] = integer;
  return cells;
}

struct MeshBuilder {
  const Grid& grid;
  TerrainSurface surface;
  glm::dmat3 linear;
  glm::dvec3 translation;
  glm::dvec3 columnStep;
  glm::dvec3 rowStep;
  glm::dvec3 up;
  bool flip{};

  MeshBuilder(const Grid& source, const glm::dmat4& transform)
      : grid(source), linear(checkedLinear(transform)), translation(transform[3]),
        columnStep(linear * glm::dvec3(grid.projectedFromPixel[0], 0.0)),
        rowStep(linear * glm::dvec3(grid.projectedFromPixel[1], 0.0)),
        up(linear[2]) {
    const double facing = glm::dot(glm::cross(columnStep, rowStep), up);
    if (!std::isfinite(facing) || facing == 0.0)
      throw std::invalid_argument("Terrain registration collapses the sample surface.");
    flip = facing < 0.0;
  }

  [[nodiscard]] Vertex makeVertex(uint32_t column, uint32_t row) const {
    if (!grid.valid(column, row)) return {};
    const auto projected = grid.projected({column, row});
    const auto position = linear * glm::dvec3(projected, grid.height(column, row)) + translation;
    constexpr double limit = std::numeric_limits<float>::max();
    if (!finite(position) || (std::max)({std::abs(position.x), std::abs(position.y),
                                       std::abs(position.z)}) > limit)
      throw std::invalid_argument("Terrain vertices need a finite, rebased project frame.");
    const auto gradient = [&](uint32_t at, uint32_t count, auto sample) {
      const auto lower = at > 0u ? sample(at - 1u) : std::optional<double>{};
      const auto upper = at + 1u < count ? sample(at + 1u) : std::optional<double>{};
      if (lower && upper) return (*upper - *lower) * 0.5;
      const double center = grid.height(column, row);
      if (upper) return *upper - center;
      return lower ? center - *lower : 0.0;
    };
    const auto slopeX = gradient(column, grid.view.width, [&](uint32_t neighbor) {
      return grid.valid(neighbor, row) ? std::optional{grid.height(neighbor, row)} : std::nullopt;
    });
    const auto slopeY = gradient(row, grid.view.height, [&](uint32_t neighbor) {
      return grid.valid(column, neighbor) ? std::optional{grid.height(column, neighbor)} : std::nullopt;
    });
    const auto normal = glm::cross(columnStep + up * slopeX, rowStep + up * slopeY);
    const double length = std::hypot(normal.x, normal.y, normal.z);
    if (!std::isfinite(length) || length <= 0.0)
      throw std::invalid_argument("Terrain sample slope exceeds the supported numeric range.");
    return {.position = glm::vec3(position), .normal = glm::vec3(normal * ((flip ? -1.0 : 1.0) / length))};
  }

  void triangle(std::vector<uint32_t>& output, uint32_t first, uint32_t second, uint32_t third) const {
    output.push_back(first);
    output.push_back(flip ? third : second);
    output.push_back(flip ? second : third);
  }

  void cell(std::vector<uint32_t>& output, uint32_t x, uint32_t y) const {
    if (!grid.completeCell(x, y)) return;
    const auto a = grid.vertex(x, y);
    const auto b = grid.vertex(x + 1u, y);
    const auto c = grid.vertex(x, y + 1u);
    const auto d = grid.vertex(x + 1u, y + 1u);
    triangle(output, a, b, d);
    triangle(output, a, d, c);
  }
};

struct Block {
  uint32_t x{}, y{}, endX{}, endY{};
  bool coarse{};
  double rangeError{};
};

[[nodiscard]] Block CoarseBlock(const Grid& grid, uint32_t x, uint32_t y, uint32_t step,
                                std::stop_token stop) {
  Block block{x, y, (std::min)(x + step, grid.view.width - 1u),
                    (std::min)(y + step, grid.view.height - 1u)};
  if (block.endX - x < 2u || block.endY - y < 2u) return block;
  if (!grid.valid(x, y) || !grid.valid(block.endX, y) || !grid.valid(x, block.endY))
    return block;

  // The affine height trend is reproduced by any triangulation of the block.
  // The remaining height range bounds the difference of both triangulations,
  // including edge crossings that are not original grid sample positions.
  const double base = grid.height(x, y);
  const auto slopeX = (grid.height(block.endX, y) - base) / (block.endX - x);
  const auto slopeY = (grid.height(x, block.endY) - base) / (block.endY - y);
  double lower = 0.0;
  double upper = 0.0;
  for (uint32_t row = y; row <= block.endY; ++row) {
    util::checkModelImportCancellation(stop);
    for (uint32_t column = x; column <= block.endX; ++column) {
      if (!grid.valid(column, row)) return block;
      const double residual = grid.height(column, row) -
          evaluatePlane(base, {slopeX, slopeY}, {column - x, row - y});
      if (!std::isfinite(residual)) return block;
      lower = (std::min)(lower, residual);
      upper = (std::max)(upper, residual);
    }
  }
  block.coarse = true;
  block.rangeError = upper - lower;
  return block;
}

void AppendBlock(const MeshBuilder& mesh, std::vector<uint32_t>& output, const Block& block,
                 bool top, bool right, bool bottom, bool left) {
  const auto& grid = mesh.grid;
  if (!block.coarse) {
    for (uint32_t y = block.y; y < block.endY; ++y)
      for (uint32_t x = block.x; x < block.endX; ++x)
        mesh.cell(output, x, y);
    return;
  }
  const auto a = grid.vertex(block.x, block.y);
  const auto b = grid.vertex(block.endX, block.y);
  const auto c = grid.vertex(block.x, block.endY);
  const auto d = grid.vertex(block.endX, block.endY);
  if (!top && !right && !bottom && !left) {
    mesh.triangle(output, a, b, d);
    mesh.triangle(output, a, d, c);
    return;
  }

  // A fine neighbour (or the outer boundary) retains every original edge
  // vertex. The fan consumes exactly the same edge segments on both sides.
  const auto center = grid.vertex(block.x + (block.endX - block.x) / 2u,
                                  block.y + (block.endY - block.y) / 2u);
  if (top) {
    for (uint32_t x = block.x; x < block.endX; ++x)
      mesh.triangle(output, center, grid.vertex(x, block.y), grid.vertex(x + 1u, block.y));
  } else {
    mesh.triangle(output, center, a, b);
  }
  if (right) {
    for (uint32_t y = block.y; y < block.endY; ++y)
      mesh.triangle(output, center, grid.vertex(block.endX, y), grid.vertex(block.endX, y + 1u));
  } else {
    mesh.triangle(output, center, b, d);
  }
  if (bottom) {
    for (uint32_t x = block.endX; x > block.x; --x)
      mesh.triangle(output, center, grid.vertex(x, block.endY), grid.vertex(x - 1u, block.endY));
  } else {
    mesh.triangle(output, center, d, c);
  }
  if (left) {
    for (uint32_t y = block.endY; y > block.y; --y)
      mesh.triangle(output, center, grid.vertex(block.x, y), grid.vertex(block.x, y - 1u));
  } else {
    mesh.triangle(output, center, c, a);
  }
}

void BuildLods(MeshBuilder& mesh, std::stop_token stop) {
  const auto& grid = mesh.grid;
  const double heightScale = std::hypot(mesh.up.x, mesh.up.y, mesh.up.z);
  const double spacing = (std::min)(glm::length(mesh.columnStep), glm::length(mesh.rowStep));
  size_t previousCount = mesh.surface.indices.size();
  float previousError = 0.0f;
  for (const uint32_t step : {2u, 4u, 8u}) {
    const uint32_t columns = (grid.view.width - 2u) / step + 1u;
    const uint32_t rows = (grid.view.height - 2u) / step + 1u;
    std::vector<Block> blocks;
    blocks.reserve(static_cast<size_t>(columns) * rows);
    for (uint32_t row = 0; row < rows; ++row) {
      util::checkModelImportCancellation(stop);
      for (uint32_t column = 0; column < columns; ++column)
        blocks.push_back(CoarseBlock(grid, column * step, row * step, step, stop));
    }

    TriangleLod level;
    level.indices.reserve(previousCount / 2u);
    double error = 0.0;
    for (uint32_t row = 0; row < rows; ++row) {
      util::checkModelImportCancellation(stop);
      for (uint32_t column = 0; column < columns; ++column) {
        const size_t index = static_cast<size_t>(row) * columns + column;
        const auto& block = blocks[index];
        const bool top = row == 0u || !blocks[index - columns].coarse;
        const bool right = column + 1u == columns || !blocks[index + 1u].coarse;
        const bool bottom = row + 1u == rows || !blocks[index + columns].coarse;
        const bool left = column == 0u || !blocks[index - 1u].coarse;
        AppendBlock(mesh, level.indices, block, top, right, bottom, left);
        if (block.coarse)
          error = (std::max)(error, block.rangeError * heightScale);
      }
    }
    if (level.indices.empty() || level.indices.size() * 5u > previousCount * 4u)
      continue;
    // Keep uniform near-field sampling even on an exactly planar ramp. This
    // positive density floor remains a conservative screen-space error bound.
    error = (std::max)(error, spacing * step * 0.125);
    if (!std::isfinite(error) || error >= std::numeric_limits<float>::max()) break;
    level.maxError = (std::max)(previousError, std::nextafter(static_cast<float>(error),
                                      std::numeric_limits<float>::infinity()));
    if (!std::isfinite(level.maxError)) break;
    previousCount = level.indices.size();
    previousError = level.maxError;
    mesh.surface.lods.push_back(std::move(level));
  }
}

struct PixelRay {
  glm::dvec2 start;
  glm::dvec2 direction;
  double height;
  double heightSlope;

  [[nodiscard]] glm::dvec2 at(double t) const {
    return {std::fma(direction.x, t, start.x), std::fma(direction.y, t, start.y)};
  }
};

struct SurfaceIntersection {
  double t;
  glm::dvec2 pixel;
  double height;
};

[[nodiscard]] double InterestTolerance(glm::dvec2 pixel) {
  return kGridEpsilon * (std::max)({1.0, std::abs(pixel.x), std::abs(pixel.y)});
}

void FindIntersection(const Grid& grid, const PixelRay& ray, uint32_t x, uint32_t y,
                      double first, double last, std::optional<SurfaceIntersection>& closest) {
  if (!grid.completeCell(x, y)) return;
  const auto slopes = planes(grid, x, y);
  const glm::dvec2 cell{static_cast<double>(x), static_cast<double>(y)};
  const auto start = ray.at(first) - cell;
  const double heightAtStart = std::fma(ray.heightSlope, first, ray.height);
  const auto test = [&](glm::dvec2 slope, bool lowerTriangle) {
    const double difference = ray.heightSlope - glm::dot(slope, ray.direction);
    if (difference == 0.0 || !std::isfinite(difference))
      return; // Coplanar/grazing rays have no unique first intersection.
    const double t = first + (evaluatePlane(slopes.a, slope, start) - heightAtStart) / difference;
    if (!std::isfinite(t) || (closest && t >= closest->t)) return;
    const auto tolerance = kGridEpsilon * (std::max)({1.0, std::abs(first), std::abs(t)});
    if (t < first - tolerance || t > last + tolerance) return;
    const auto point = ray.at(t);
    const auto local = point - cell;
    const double edgeTolerance = InterestTolerance(point);
    if (local.x < -edgeTolerance || local.y < -edgeTolerance ||
        local.x > 1.0 + edgeTolerance || local.y > 1.0 + edgeTolerance ||
        (lowerTriangle ? local.y - local.x : local.x - local.y) > edgeTolerance)
      return;
    const auto bounded = glm::clamp(local, glm::dvec2(0.0), glm::dvec2(1.0));
    const double height = evaluatePlane(slopes.a, slope, bounded);
    if (std::isfinite(height))
      closest = SurfaceIntersection{(std::clamp)(t, first, last), cell + bounded, height};
  };
  test(slopes.firstSlope, true);
  test(slopes.secondSlope, false);
}

[[nodiscard]] bool ClipRayAxis(double position, double direction, double maximum,
                               double& first, double& last) {
  if (direction == 0.0) return position >= 0.0 && position <= maximum;
  double near = -position / direction;
  double far = (maximum - position) / direction;
  if (near > far) std::swap(near, far);
  first = (std::max)(first, near);
  last = (std::min)(last, far);
  return first <= last;
}

struct MarchAxis {
  double start, direction;
  int32_t cell;
  int32_t step;
  uint32_t samples;

  MarchAxis(double position, double velocity, uint32_t sampleCount)
      : start(position), direction(velocity),
        cell(static_cast<int32_t>(velocity < 0.0 ? std::ceil(position) - 1.0 : std::floor(position))),
        step(velocity > 0.0 ? 1 : -1), samples(sampleCount) {
    cell = (std::clamp)(cell, 0, static_cast<int32_t>(samples - 2u));
  }

  [[nodiscard]] double crossing() const {
    if (direction == 0.0) return std::numeric_limits<double>::infinity();
    return (static_cast<double>(cell + (step > 0 ? 1 : 0)) - start) / direction;
  }

  [[nodiscard]] bool inside() const {
    return cell >= 0 && cell < static_cast<int32_t>(samples - 1u);
  }

  [[nodiscard]] AxisCells currentCells() const {
    if (!inside()) return {};
    if (direction == 0.0) return incidentCells(start, samples);
    return {{{static_cast<uint32_t>(cell), 0u}}, 1u};
  }
};

void AppendSectionCell(const Grid& grid, const glm::dmat4& projectFromGrid, const PixelRay& ray,
    uint32_t x, uint32_t y, double first, double last, double cropEntry, double lengthMetres,
    std::vector<TerrainSectionSegment>& profile) {
  const auto face = planes(grid, x, y);
  const glm::dvec2 cell(x, y);
  const auto localAt = [&](double t) {
    return glm::clamp(ray.at(t) - cell, glm::dvec2(0.0), glm::dvec2(1.0));
  };
  const auto append = [&](double from, double to, glm::dvec2 slope) {
    const double fromStation = (cropEntry + from) * lengthMetres;
    const double toStation = (cropEntry + to) * lengthMetres;
    if (fromStation >= toStation) return;

    const auto heightMetres = [&](glm::dvec2 local) {
      const double height = evaluatePlane(face.a, slope, local);
      const auto horizontal = grid.projected(cell + local);
      return (projectFromGrid * glm::dvec4(horizontal, height, 1.0)).y;
    };
    const double fromHeight = heightMetres(localAt(from));
    const double toHeight = heightMetres(localAt(to));
    if (std::isfinite(fromHeight) && std::isfinite(toHeight))
      profile.push_back({fromStation, toStation, fromHeight, toHeight});
  };

  const auto start = localAt(first);
  const auto end = localAt(last);
  const double startSide = start.x - start.y;
  const double endSide = end.x - end.y;
  const auto slope = [&](double side) { return side >= 0.0 ? face.firstSlope : face.secondSlope; };
  if ((startSide < 0.0 && endSide > 0.0) || (startSide > 0.0 && endSide < 0.0)) {
    const double crossing = std::lerp(first, last, startSide / (startSide - endSide));
    append(first, crossing, slope(startSide));
    append(crossing, last, slope(endSide));
  } else {
    append(first, last, slope(startSide + endSide));
  }
}

[[nodiscard]] std::optional<SurfaceIntersection> MarchSurface(
    const Grid& grid, PixelRay ray, double first, double last) {
  const auto maxPixel = glm::dvec2(grid.view.width - 1u, grid.view.height - 1u);
  // Move the numerical origin to the first active pixel before visiting cells.
  ray.start = glm::clamp(ray.at(first), glm::dvec2(0.0), maxPixel);
  ray.start = grid.snap(ray.start, grid.projected(ray.start));
  ray.height = std::fma(ray.heightSlope, first, ray.height);
  const double duration = last - first;
  if (!std::isfinite(ray.height) || std::isnan(duration)) return std::nullopt;

  MarchAxis column(ray.start.x, ray.direction.x, grid.view.width);
  MarchAxis row(ray.start.y, ray.direction.y, grid.view.height);
  const auto touchingFaces = [&](double t, std::optional<SurfaceIntersection>& hit) {
    // At a simultaneous row/column crossing, a face beside the diagonal
    // traversal can touch the ray only at the vertex.
    const auto edge = ray.at(t);
    const auto snapped = grid.snap(edge, grid.projected(edge));
    for (const auto y : incidentCells(snapped.y, grid.view.height))
      for (const auto x : incidentCells(snapped.x, grid.view.width))
        FindIntersection(grid, ray, x, y, t, t, hit);
  };
  double segmentStart = 0.0;
  const uint32_t cellLimit = grid.view.width + grid.view.height + 2u;
  for (uint32_t step = 0; step < cellLimit && column.inside() && row.inside(); ++step) {
    const auto nextColumn = column.crossing();
    const auto nextRow = row.crossing();
    const auto segmentEnd = (std::max)(segmentStart, (std::min)({nextColumn, nextRow, duration}));
    std::optional<SurfaceIntersection> hit;

    if (step == 0u) touchingFaces(segmentStart, hit);
    if (!hit) {
      for (const auto y : row.currentCells())
        for (const auto x : column.currentCells())
          FindIntersection(grid, ray, x, y, segmentStart, segmentEnd, hit);
    }
    if (!hit && std::isfinite(segmentEnd)) touchingFaces(segmentEnd, hit);
    if (hit) {
      hit->t += first;
      return hit;
    }
    if (segmentEnd >= duration) break;
    if (nextColumn <= segmentEnd) column.cell += column.step;
    if (nextRow <= segmentEnd) row.cell += row.step;
    segmentStart = segmentEnd;
  }
  return std::nullopt;
}

} // namespace

TerrainSurface BuildTerrainSurface(const TerrainGridView& view,
                                   const glm::dmat4& projectFromGrid, std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  const Grid grid(view);
  if (!grid.hasCells()) return {};
  MeshBuilder mesh(grid, projectFromGrid);
  const auto maximumIndices = static_cast<size_t>(grid.view.width - 1u) * (grid.view.height - 1u) * 6u;
  mesh.surface.indices.reserve(maximumIndices);
  for (uint32_t row = 0; row + 1u < view.height; ++row) {
    for (uint32_t column = 0; column + 1u < view.width; ++column) {
      if ((column & 255u) == 0u) util::checkModelImportCancellation(stop);
      mesh.cell(mesh.surface.indices, column, row);
    }
  }
  if (mesh.surface.indices.empty()) return {};
  mesh.surface.vertices.reserve(view.elevations.size());
  for (uint32_t row = 0; row < view.height; ++row) {
    for (uint32_t column = 0; column < view.width; ++column) {
      if ((column & 255u) == 0u) util::checkModelImportCancellation(stop);
      mesh.surface.vertices.push_back(mesh.makeVertex(column, row));
    }
  }
  BuildLods(mesh, stop);
  util::checkModelImportCancellation(stop);
  return std::move(mesh.surface);
}

std::optional<double> SampleTerrainElevation(const TerrainGridView& view, double easting, double northing) {
  const Grid grid(view);
  const glm::dvec2 coordinate{easting, northing};
  if (!finite(coordinate)) return std::nullopt;
  const auto position = grid.snap(grid.pixel(coordinate), coordinate);
  if (!finite(position) || position.x < 0.0 || position.y < 0.0 ||
      position.x > view.width - 1u || position.y > view.height - 1u)
    return std::nullopt;
  const auto baseColumn = static_cast<uint32_t>(position.x);
  const auto baseRow = static_cast<uint32_t>(position.y);
  if (position.x == baseColumn && position.y == baseRow)
    return grid.valid(baseColumn, baseRow) ? std::optional{grid.height(baseColumn, baseRow)} : std::nullopt;

  for (const auto row : incidentCells(position.y, view.height)) {
    for (const auto column : incidentCells(position.x, view.width)) {
      if (!grid.completeCell(column, row)) continue;
      const auto face = planes(grid, column, row);
      const auto local = position - glm::dvec2(column, row);
      const auto height = evaluatePlane(face.a, local.y <= local.x ? face.firstSlope : face.secondSlope, local);
      if (std::isfinite(height)) return height;
    }
  }
  return std::nullopt;
}

std::optional<TerrainSurfaceHit> PickTerrainSurface(const TerrainGridView& view,
    const glm::dmat4& projectFromGrid, glm::dvec3 rayOrigin, glm::dvec3 rayDirection) {
  const Grid grid(view);
  if (!grid.hasCells() || !finite(rayOrigin) || !finite(rayDirection) || rayDirection == glm::dvec3(0.0))
    return std::nullopt;
  const auto linear = checkedLinear(projectFromGrid);
  const auto inverse = glm::inverse(linear);
  const auto translation = glm::dvec3(projectFromGrid[3]);
  const auto rawOrigin = inverse * (rayOrigin - translation);
  const auto rawDirection = inverse * rayDirection;
  if (!finite(rawOrigin) || !finite(rawDirection)) return std::nullopt;
  const auto rawHorizontal = glm::dvec2(rawOrigin);
  const PixelRay ray{grid.snap(grid.pixel(rawHorizontal), rawHorizontal),
      grid.pixelFromProjected * glm::dvec2(rawDirection), rawOrigin.z, rawDirection.z};
  if (!finite(ray.start) || !finite(ray.direction)) return std::nullopt;

  double first = 0.0;
  double last = std::numeric_limits<double>::infinity();
  if (!ClipRayAxis(ray.start.x, ray.direction.x, view.width - 1u, first, last) ||
      !ClipRayAxis(ray.start.y, ray.direction.y, view.height - 1u, first, last) ||
      !std::isfinite(first))
    return std::nullopt;
  const auto found = MarchSurface(grid, ray, first, last);
  if (!found || !std::isfinite(found->t)) return std::nullopt;
  const auto location = grid.projected(found->pixel);
  const auto position = linear * glm::dvec3(location, found->height) + translation;
  if (!finite(position)) return std::nullopt;
  return TerrainSurfaceHit{position, location.x, location.y, found->height, found->t};
}

std::vector<TerrainSectionSegment> BuildTerrainSectionProfile(const TerrainGridView& view,
    const glm::dmat4& projectFromGrid, glm::dvec2 projectStartXZ, glm::dvec2 projectEndXZ) {
  const Grid grid(view);
  const auto difference = projectEndXZ - projectStartXZ;
  const double lengthMetres = std::hypot(difference.x, difference.y);
  if (!grid.hasCells() || !std::isfinite(lengthMetres) || lengthMetres == 0.0) return {};

  const auto linear = checkedLinear(projectFromGrid);
  if (linear[2].x != 0.0 || linear[2].z != 0.0)
    throw std::invalid_argument("Terrain section registration must map elevation to project Y.");
  const auto inverse = glm::inverse(linear);
  const glm::dvec3 translation(projectFromGrid[3]);
  const auto pixelAt = [&](glm::dvec2 project) {
    const auto raw = glm::dvec2(inverse * (glm::dvec3(project.x, 0.0, project.y) - translation));
    return grid.snap(grid.pixel(raw), raw);
  };
  const auto start = pixelAt(projectStartXZ);
  const PixelRay original{start, pixelAt(projectEndXZ) - start, 0.0, 0.0};
  if (!finite(original.start) || !finite(original.direction) || original.direction == glm::dvec2(0.0)) return {};

  const glm::dvec2 maximum(view.width - 1u, view.height - 1u);
  double first = 0.0;
  double last = 1.0;
  if (!ClipRayAxis(original.start.x, original.direction.x, maximum.x, first, last) ||
      !ClipRayAxis(original.start.y, original.direction.y, maximum.y, first, last) || first >= last)
    return {};

  PixelRay ray = original;
  ray.start = glm::clamp(ray.at(first), glm::dvec2(0.0), maximum);
  ray.start = grid.snap(ray.start, grid.projected(ray.start));
  MarchAxis column(ray.start.x, ray.direction.x, view.width);
  MarchAxis row(ray.start.y, ray.direction.y, view.height);
  const double duration = last - first;

  std::vector<TerrainSectionSegment> profile;
  const auto traceInterval = [&](double from, double to) {
    if (from >= to) return;
    // A line coincident with a grid edge may use either adjacent complete
    // cell. Both share the same surface on that edge, so emit it only once.
    for (const auto y : row.currentCells()) {
      for (const auto x : column.currentCells()) {
        if (!grid.completeCell(x, y)) continue;
        AppendSectionCell(grid, projectFromGrid, ray, x, y, from, to, first, lengthMetres, profile);
        return;
      }
    }
  };
  double from = 0.0;
  const uint32_t cellLimit = view.width + view.height + 2u;
  for (uint32_t step = 0; step < cellLimit && column.inside() && row.inside(); ++step) {
    const double nextColumn = column.crossing();
    const double nextRow = row.crossing();
    const double to = (std::max)(from, (std::min)({nextColumn, nextRow, duration}));
    traceInterval(from, to);
    if (to >= duration) break;
    if (nextColumn <= to) column.cell += column.step;
    if (nextRow <= to) row.cell += row.step;
    from = to;
  }
  return profile;
}

} // namespace container::geometry
